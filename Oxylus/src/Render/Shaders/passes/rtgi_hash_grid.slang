import common;
import gpu;
import scene;
import rtgi_common;

#include <rtgi_hash_grid.slang>

[[vk::binding(0, 0)]] ConstantBuffer<Camera> camera;
[[vk::binding(1, 0)]] Texture2D<f32> half_res_depth;
[[vk::binding(2, 0)]] Texture2D<u32> half_res_face_normal;
[[vk::binding(3, 0)]] RWStructuredBuffer<RTGIHashGridCell> cells;
[[vk::binding(4, 0)]] [[format("rgba32ui")]] RWTexture2D<u32x4> pixel_cell_output;
[[vk::binding(5, 0)]] RWStructuredBuffer<RTGIHashGridCounters> counters;
[[vk::binding(6, 0)]] RWStructuredBuffer<u32> segment_cells;
[[vk::binding(7, 0)]] RWStructuredBuffer<u32> pixel_list;
[[vk::binding(8, 0)]] Texture2D<u32x4> pixel_cell_image;
[[vk::binding(9, 0)]] Texture2D<f32x4> diffuse_image;
[[vk::binding(10, 0)]] Texture2D<f32x2> diffuse2_image;
[[vk::binding(11, 0)]] [[format("r8ui")]] Texture2D<u32> ray_count_image;
[[vk::binding(12, 0)]] RWStructuredBuffer<u32> keys;
[[vk::binding(13, 0)]] RWStructuredBuffer<u32> candidate_cells;
[[vk::binding(14, 0)]] StructuredBuffer<RTGIHashGridTraceResult> trace_results;
[[vk::binding(15, 0)]] Texture2D<f32> gradient_lambda_image;

static const f32 RTGI_HASH_GRID_MIN_STORED_SAMPLE_COUNT = 0.25;
static const f32 RTGI_HASH_GRID_SCREEN_HISTORY = 16.0;
static const f32 RTGI_HASH_GRID_GRADIENT_DEAD_ZONE = 0.02;
static const f32 RTGI_HASH_GRID_GRADIENT_GAIN = 2.0;

// counts the pixel into the cell at level and returns the cell, index_in_cell is the old pixel count
func rtgi_hash_grid_query_cell(
    f32x3 position,
    f32x3 face_normal,
    u32 level,
    in RTGIHashGridParams params,
    u32 frame_index,
    out u32 index_in_cell
) -> u32 {
    index_in_cell = 0u;
    let key = rtgi_hash_grid_key_at_level(position, rtgi_hash_grid_normal_bucket(face_normal), level, params);
    bool is_inserted;
    let cell = rtgi_hash_grid_find_or_insert(keys, key, is_inserted);
    if (cell == RTGI_HASH_GRID_INVALID_CELL) {
        return RTGI_HASH_GRID_INVALID_CELL;
    }

    if (is_inserted) {
        rtgi_hash_grid_init_from_neighbor_levels(keys, cells, cell, key);
    }

    InterlockedAdd(cells[cell].pixel_count, 1u, index_in_cell);
    if (rtgi_hash_grid_is_sample_candidate(index_in_cell, cell, frame_index, is_inserted)) {
        rtgi_hash_grid_try_write_sample(cells, cell, position, face_normal);
    }

    return cell;
}

// every geometry pixel counts itself into its primary cell and, inside a level blend region, the other level's cell
[[shader("compute")]]
[numthreads(8, 8, 1)]
func cs_query(u32x2 half_pixel : SV_DispatchThreadID, uniform RTGISettings settings) {
    if (any(half_pixel >= settings.half_size)) {
        return;
    }

    let invalid = u32x4(RTGI_HASH_GRID_INVALID_CELL, 0u, RTGI_HASH_GRID_INVALID_CELL, 0u);
    let load = u32x3(half_pixel, 0u);
    let depth = half_res_depth.Load(load);
    if (depth == 0.0) {
        pixel_cell_output[half_pixel] = invalid;
        return;
    }

    let uv = f32x2(half_pixel * 2u + 1u) / camera.resolution;
    let position = camera.world_position_from_linear_depth(uv, depth);
    let face_normal = com::decompress_normal_32(half_res_face_normal.Load(load));
    let params = rtgi_hash_grid_params(settings);
    let blend = rtgi_hash_grid_surface_blend(position, face_normal, camera.position.xyz, params);

    u32 index;
    let cell = rtgi_hash_grid_query_cell(position, face_normal, blend.primary, params, settings.frame_index, index);
    var result = invalid;
    if (cell != RTGI_HASH_GRID_INVALID_CELL) {
        result.xy = u32x2(cell, index);
    }

    if (blend.p_other > 0.0) {
        u32 index2;
        let cell2 = rtgi_hash_grid_query_cell(position, face_normal, blend.other, params, settings.frame_index, index2);
        if (cell2 != RTGI_HASH_GRID_INVALID_CELL) {
            result.zw = u32x2(cell2, index2);
        }
    }

    pixel_cell_output[half_pixel] = result;
}

// one thread per slot, untouched cells age and free, touched ones reserve their pixel list segment and hit-only ones
// with a sample become trace candidates
[[shader("compute")]]
[numthreads(64, 1, 1)]
func cs_allocate(u32 slot : SV_DispatchThreadID, uniform RTGISettings settings) {
    if (slot >= RTGI_HASH_GRID_CAPACITY) {
        return;
    }

    if (keys[slot] == 0u) {
        return;
    }

    let hit_count = cells[slot].hit_count;
    cells[slot].hit_count = 0u;
    let flags = cells[slot].flags;
    cells[slot].flags = flags & ~RTGI_HASH_GRID_CELL_SAMPLE_CLAIMED;

    let pixel_count = cells[slot].pixel_count;
    if (pixel_count > 0u) {
        cells[slot].frames_untouched = 0u;
        u32 segment;
        InterlockedAdd(counters[0].segment_count, 1u, segment);
        u32 list_offset;
        InterlockedAdd(counters[0].pixel_offset, pixel_count, list_offset);
        cells[slot].list_offset = list_offset;
        segment_cells[segment] = slot;
        return;
    }

    if (hit_count > 0u) {
        cells[slot].frames_untouched = 0u;
        if ((flags & RTGI_HASH_GRID_CELL_HAS_SAMPLE) != 0u) {
            u32 index;
            InterlockedAdd(counters[0].candidate_count, 1u, index);
            if (index < RTGI_HASH_GRID_CAPACITY) {
                candidate_cells[index] = slot;
            }
        }

        return;
    }

    let frames_untouched = cells[slot].frames_untouched + 1u;
    if (frames_untouched > settings.hash_grid_max_untouched_frames) {
        cells[slot] = (RTGIHashGridCell)0;
        keys[slot] = 0u;
        return;
    }

    cells[slot].frames_untouched = frames_untouched;
}

[[shader("compute")]]
[numthreads(8, 8, 1)]
func cs_scatter(u32x2 half_pixel : SV_DispatchThreadID, uniform RTGISettings settings) {
    if (any(half_pixel >= settings.half_size)) {
        return;
    }

    let pixel_cell = pixel_cell_image.Load(u32x3(half_pixel, 0u));
    let packed = half_pixel.x | (half_pixel.y << 16u);
    if (pixel_cell.x != RTGI_HASH_GRID_INVALID_CELL) {
        pixel_list[cells[pixel_cell.x].list_offset + pixel_cell.y] = packed;
    }

    if (pixel_cell.z != RTGI_HASH_GRID_INVALID_CELL) {
        pixel_list[cells[pixel_cell.z].list_offset + pixel_cell.w] = packed;
    }
}

// one thread per touched cell, the cell follows the mean of its pixels' fresh signal, and a gradient lambda shortens its
// history. large cells visit an even stride of their list with a start that rotates every frame
[[shader("compute")]]
[numthreads(64, 1, 1)]
func cs_blend(u32 segment : SV_DispatchThreadID, uniform RTGISettings settings) {
    if (segment >= counters[0].segment_count) {
        return;
    }

    let slot = segment_cells[segment];
    let pixel_count = cells[slot].pixel_count;
    let list_offset = cells[slot].list_offset;
    cells[slot].pixel_count = 0u;

    let strata_size = rtgi_gradient_strata_size(settings.half_size);
    var sh_y_sum = f32x4(0.0);
    var co_cg_sum = f32x2(0.0);
    var lambda_sum = 0.0;
    var valid_pixels = 0.0;
    let visit_count = min(pixel_count, RTGI_HASH_GRID_BLEND_MAX_PIXELS);
    let visit_start = com::lowbias32(settings.frame_index ^ segment) % max(pixel_count, 1u);
    for (u32 v = 0u; v < visit_count; v++) {
        // integer arithmetic, a float stride can round down and visit one pixel twice and skip another
        let i = (v * pixel_count / visit_count + visit_start) % pixel_count;
        let packed = pixel_list[list_offset + i];
        let half_pixel = u32x2(packed & 0xffffu, packed >> 16u);
        let load = u32x3(half_pixel, 0u);
        let sh_y = diffuse_image.Load(load);
        let co_cg = diffuse2_image.Load(load);
        let is_valid = and(and(all(isfinite(sh_y)), all(isfinite(co_cg))), ray_count_image.Load(load) > 0u);
        let stratum = min(half_pixel / RTGI_GRADIENT_STRATUM, strata_size - 1u);
        let lambda = gradient_lambda_image.Load(u32x3(stratum, 0u));
        sh_y_sum += select(is_valid, sh_y, f32x4(0.0));
        co_cg_sum += select(is_valid, co_cg, f32x2(0.0));
        lambda_sum += select(is_valid, lambda, 0.0);
        valid_pixels += f32(is_valid);
    }

    if (valid_pixels == 0.0) {
        return;
    }

    let cell = cells[slot];
    let frame_lambda = saturate(lambda_sum / valid_pixels);

    // the frame mean is clamped like a traced sample, so one bright frame cannot spike a cell every ray reads
    var frame_sh_y = sh_y_sum / valid_pixels;
    var frame_co_cg = co_cg_sum / valid_pixels;
    let has_reference = or(cell.sample_count > 0.0, cell.sh_y.w > 0.0);
    let max_y = RTGI_HASH_GRID_FIREFLY_RATIO * max(cell.sh_y.w, 1.0e-3);
    let frame_scale = select(and(has_reference, frame_sh_y.w > max_y), max_y / max(frame_sh_y.w, 1.0e-6), 1.0);
    frame_sh_y *= frame_scale;
    frame_co_cg *= frame_scale;
    let n_old = min(cell.sample_count, RTGI_HASH_GRID_SCREEN_HISTORY) * (1.0 - frame_lambda);
    let w = 1.0 / (n_old + 1.0);
    let sh_y = lerp(cell.sh_y, frame_sh_y, w);
    let co_cg = lerp(cell.co_cg, frame_co_cg, w);
    let sample_count = max(min(n_old + 1.0, RTGI_HASH_GRID_SCREEN_HISTORY), RTGI_HASH_GRID_MIN_STORED_SAMPLE_COUNT);

    let is_finite = and(all(isfinite(sh_y)), all(isfinite(co_cg)));
    cells[slot].sh_y = select(is_finite, sh_y, f32x4(0.0));
    cells[slot].co_cg = select(is_finite, co_cg, f32x2(0.0));
    cells[slot].sample_count = select(is_finite, sample_count, 0.0);
}

[[shader("compute")]]
[numthreads(1, 1, 1)]
func cs_trace_args(uniform RTGISettings settings, uniform u32 budget) {
    let n = min(counters[0].candidate_count, RTGI_HASH_GRID_CAPACITY);
    let count = min(n, max(budget, 1u));
    counters[0].trace_count = count;
    counters[0].trace_stride = max(n / max(count, 1u), 1u);
    counters[0].trace_rotation = com::lowbias32(settings.frame_index) % max(n, 1u);
}

// each thread owns the cell of its result, candidates are distinct and the blend never touched them this frame
[[shader("compute")]]
[numthreads(64, 1, 1)]
func cs_integrate(u32 trace_index : SV_DispatchThreadID, uniform RTGISettings settings) {
    if (trace_index >= counters[0].trace_count) {
        return;
    }

    let result = trace_results[trace_index];
    if (result.cell >= RTGI_HASH_GRID_CAPACITY) {
        return;
    }

    let cell = cells[result.cell];
    var radiance = clamp(com::sanitize(result.radiance), 0.0, com::HALF_MAX);
    let y = com::rgb_to_ycocg(radiance).x;
    let slow_y = cell.sh_y.w;
    let has_reference = or(cell.sample_count > 0.0, slow_y > 0.0);
    let max_y = RTGI_HASH_GRID_FIREFLY_RATIO * max(slow_y, 1.0e-3);
    let is_firefly = and(has_reference, y > max_y);
    radiance *= select(is_firefly, max_y / max(y, 1.0e-6), 1.0);

    f32x4 ray_sh_y;
    f32x2 ray_co_cg;
    rtgi_radiance_to_y_co_cg_sh(radiance, com::decompress_normal_32(result.packed_dir), ray_sh_y, ray_co_cg);

    let history = max(settings.hash_grid_history_samples, 1.0);
    let gradient = select(isfinite(result.gradient), max(result.gradient, 0.0), 0.0);
    let lag_scale = saturate(1.0 - max(gradient - RTGI_HASH_GRID_GRADIENT_DEAD_ZONE, 0.0) * RTGI_HASH_GRID_GRADIENT_GAIN);
    let n_old = min(cell.sample_count, history) * lag_scale;
    let w = 1.0 / (n_old + 1.0);
    let sh_y = lerp(cell.sh_y, ray_sh_y, w);
    let co_cg = lerp(cell.co_cg, ray_co_cg, w);
    let sample_count = min(n_old + 1.0, history);

    let is_finite = and(all(isfinite(sh_y)), all(isfinite(co_cg)));
    cells[result.cell].sh_y = select(is_finite, sh_y, f32x4(0.0));
    cells[result.cell].co_cg = select(is_finite, co_cg, f32x2(0.0));
    cells[result.cell].sample_count = select(is_finite, sample_count, 0.0);
}
