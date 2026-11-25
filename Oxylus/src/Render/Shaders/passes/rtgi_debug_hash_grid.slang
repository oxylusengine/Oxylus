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
[[vk::binding(4, 0)]] StructuredBuffer<u32> keys;
[[vk::binding(5, 0)]] RWTexture2D<f32x4> debug_output;
[[vk::binding(6, 0)]] Texture2D<f32x4> debug_image;

static const u32 RTGI_HASH_GRID_DEBUG_CELLS = 0u;
static const u32 RTGI_HASH_GRID_DEBUG_RADIANCE = 1u;

// runs inside rtgi at render resolution, on the depth, normals and grid state the upscale reads
[[shader("compute")]]
[numthreads(16, 16, 1)]
func cs_main(u32x2 pixel : SV_DispatchThreadID, uniform RTGISettings settings, uniform u32 mode) {
    u32 width;
    u32 height;
    depth_image.GetDimensions(width, height);
    if (any(pixel >= u32x2(width, height))) {
        return;
    }

    let depth = depth_image.Load(u32x3(pixel, 0u));
    if (depth == 0.0) {
        debug_output[pixel] = f32x4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    let normals = normal_image.Load(u32x3(pixel, 0u));
    let face_normal = normalize(com::oct_to_vec3(normals.ba));
    let detail_normal = normalize(com::oct_to_vec3(normals.rg));

    let uv = (f32x2(pixel) + 0.5) / f32x2(f32(width), f32(height));
    let position = camera.world_position_from_linear_depth(uv, camera.linear_depth(depth));
    let grid_params = rtgi_hash_grid_params(settings);
    let camera_position = camera.position.xyz;

    var sample = rtgi_hash_grid_empty_sample();
    if (mode == RTGI_HASH_GRID_DEBUG_RADIANCE) {
        sample = rtgi_hash_grid_lookup_jittered(
            keys,
            cells,
            position,
            face_normal,
            camera_position,
            grid_params,
            rtgi_hash_grid_seed(pixel.x | (pixel.y << 16u), settings.frame_index),
            1u,
            RTGI_HASH_GRID_INVALID_CELL
        );
    } else {
        sample = rtgi_hash_grid_lookup_exact(keys, cells, position, face_normal, camera_position, grid_params);
    }

    if (sample.cell == RTGI_HASH_GRID_INVALID_CELL) {
        let stripe = select(((pixel.x + pixel.y) / 4u) % 2u == 0u, 0.35, 0.05);
        debug_output[pixel] = f32x4(f32x3(1.0, 0.0, 0.0) * stripe, 1.0);
        return;
    }

    // random hue per cell, brightness alternates per level so level borders stay visible
    let level_shade = 1.0 - 0.5 * f32(sample.level & 1u);
    let hue = f32(keys[sample.cell] & 0xffffu) * (1.0 / 65536.0);
    let cell_color = com::hsv_to_rgb(f32x3(hue, 0.75, level_shade));

    // darkens within about one render pixel of a cell face, ignoring the faces parallel to the surface
    let cell_size = rtgi_hash_grid_cell_size(sample.level, grid_params);
    let pixel_width = length(position - camera_position) * settings.hash_grid_pixel_width_per_distance * 0.5;
    let cell_frac = frac(position / cell_size);
    let edge_distance = min(cell_frac, 1.0 - cell_frac) * cell_size;
    let normal_axis = rtgi_hash_grid_normal_bucket(face_normal) / 2u;
    let min_edge = min(
        min(select(normal_axis == 0u, 1.0e30, edge_distance.x), select(normal_axis == 1u, 1.0e30, edge_distance.y)),
        select(normal_axis == 2u, 1.0e30, edge_distance.z)
    );
    let border_shade = select(min_edge < pixel_width, 0.25, 1.0);

    let radiance = rtgi_sh_resolve_diffuse(sample.sh_y, sample.co_cg, detail_normal) / RTGI_RADIANCE_SCALE;
    let radiance_color = radiance / (1.0 + radiance);

    let samples_color = com::inferno(saturate(sample.sample_count / max(settings.hash_grid_history_samples, 1.0)));

    debug_output[pixel] = f32x4(
        select(
            mode == RTGI_HASH_GRID_DEBUG_CELLS,
            cell_color * border_shade,
            select(mode == RTGI_HASH_GRID_DEBUG_RADIANCE, radiance_color, samples_color)
        ),
        1.0
    );
}

[[shader("fragment")]]
func fs_main(VertexOutput input) -> f32x4 {
    u32 width;
    u32 height;
    debug_image.GetDimensions(width, height);
    let pixel = min(u32x2(input.tex_coord * f32x2(f32(width), f32(height))), u32x2(width - 1u, height - 1u));
    return debug_image.Load(u32x3(pixel, 0u));
}
