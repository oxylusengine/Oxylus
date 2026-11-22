import common;
import gpu;
import scene;
import rtgi_common;

#include <rtgi_hash_grid.slang>

[[vk::binding(0, 0)]] ConstantBuffer<Camera> camera;
[[vk::binding(1, 0)]] Texture2D<f32> half_res_depth;
[[vk::binding(2, 0)]] Texture2D<u32> half_res_face_normal;
[[vk::binding(3, 0)]] RWStructuredBuffer<RTGIHashGridCell> cells;
[[vk::binding(4, 0)]] [[format("rg32ui")]] RWTexture2D<u32x2> pixel_cell_output;
[[vk::binding(5, 0)]] RWStructuredBuffer<u32> counters;
[[vk::binding(6, 0)]] RWStructuredBuffer<u32> segment_cells;
[[vk::binding(7, 0)]] RWStructuredBuffer<u32> pixel_list;
[[vk::binding(8, 0)]] Texture2D<u32x2> pixel_cell_image;
[[vk::binding(9, 0)]] Texture2D<f32x4> diffuse_image;
[[vk::binding(10, 0)]] Texture2D<f32x2> diffuse2_image;
[[vk::binding(11, 0)]] [[format("r16ui")]] Texture2D<u32> sample_count_image;

static const u32 COUNTER_SEGMENT_COUNT = 0u;
static const u32 COUNTER_PIXEL_OFFSET = 1u;

// a larger parent cell keeps none of its samples, its mean covered about 4x the surface
static const f32 RTGI_HASH_GRID_INIT_FROM_LARGER_SAMPLE_FRACTION = 0.0;
static const f32 RTGI_HASH_GRID_INIT_SAMPLE_FRACTION = 0.5;
static const f32 RTGI_HASH_GRID_MIN_STORED_SAMPLE_COUNT = 0.25;

func rtgi_hash_grid_init_consider(in RTGIHashGridKey key, inout u32 best_cell, inout f32 best_samples) {
    let cell = rtgi_hash_grid_find(cells, key);
    if (cell == RTGI_HASH_GRID_INVALID_CELL) {
        return;
    }

    let samples = cells[cell].sample_count;
    let is_better = samples > best_samples;
    best_samples = select(is_better, samples, best_samples);
    best_cell = select(is_better, cell, best_cell);
}

// a new cell starts from the matching cell one level up or the 8 one level down with the most samples
func rtgi_hash_grid_init_from_neighbor_levels(u32 new_cell, in RTGIHashGridKey key) {
    var best_cell = RTGI_HASH_GRID_INVALID_CELL;
    var best_samples = 0.0;
    if (key.level < RTGI_HASH_GRID_MAX_LEVEL) {
        var parent = key;
        parent.level = key.level + 1u;
        parent.coord = key.coord >> 1;
        rtgi_hash_grid_init_consider(parent, best_cell, best_samples);
    }

    // the parent goes first so a child only wins with more samples
    let parent_cell = best_cell;
    if (key.level > 0u) {
        var child = key;
        child.level = key.level - 1u;
        for (u32 i = 0u; i < 8u; i++) {
            child.coord = key.coord * 2 + i32x3(i32(i & 1u), i32((i >> 1u) & 1u), i32((i >> 2u) & 1u));
            rtgi_hash_grid_init_consider(child, best_cell, best_samples);
        }
    }

    if (best_cell == RTGI_HASH_GRID_INVALID_CELL) {
        return;
    }

    let fraction = select(
        best_cell == parent_cell,
        RTGI_HASH_GRID_INIT_FROM_LARGER_SAMPLE_FRACTION,
        RTGI_HASH_GRID_INIT_SAMPLE_FRACTION
    );
    cells[new_cell].sh_y = cells[best_cell].sh_y;
    cells[new_cell].co_cg = cells[best_cell].co_cg;
    cells[new_cell].sample_count = best_samples * fraction;
}

// every geometry pixel counts itself into its cell, the old count is its index in the cell's pixel list
[[shader("compute")]]
[numthreads(8, 8, 1)]
func cs_query(u32x2 half_pixel : SV_DispatchThreadID, uniform RTGISettings settings) {
    if (any(half_pixel >= settings.half_size)) {
        return;
    }

    let load = u32x3(half_pixel, 0u);
    let depth = half_res_depth.Load(load);
    if (depth == 0.0) {
        pixel_cell_output[half_pixel] = u32x2(RTGI_HASH_GRID_INVALID_CELL, 0u);
        return;
    }

    let uv = f32x2(half_pixel * 2u + 1u) / camera.resolution;
    let world_position = camera.world_position_from_linear_depth(uv, depth);
    let face_normal = com::decompress_normal_32(half_res_face_normal.Load(load));
    let key = rtgi_hash_grid_make_key(world_position, face_normal, camera.position.xyz, rtgi_hash_grid_params(settings));

    bool is_inserted;
    let cell = rtgi_hash_grid_find_or_insert(cells, key, is_inserted);
    if (cell == RTGI_HASH_GRID_INVALID_CELL) {
        pixel_cell_output[half_pixel] = u32x2(RTGI_HASH_GRID_INVALID_CELL, 0u);
        return;
    }

    if (is_inserted) {
        rtgi_hash_grid_init_from_neighbor_levels(cell, key);
    }

    u32 index_in_cell;
    InterlockedAdd(cells[cell].pixel_count, 1u, index_in_cell);
    pixel_cell_output[half_pixel] = u32x2(cell, index_in_cell);
}

// one thread per slot, untouched cells age and free, touched ones reserve their pixel list segment
[[shader("compute")]]
[numthreads(64, 1, 1)]
func cs_allocate(u32 slot : SV_DispatchThreadID, uniform RTGISettings settings) {
    if (slot >= RTGI_HASH_GRID_CAPACITY) {
        return;
    }

    if (cells[slot].key == 0u) {
        return;
    }

    let pixel_count = cells[slot].pixel_count;
    if (pixel_count > 0u) {
        cells[slot].frames_untouched = 0u;
        u32 segment;
        InterlockedAdd(counters[COUNTER_SEGMENT_COUNT], 1u, segment);
        u32 list_offset;
        InterlockedAdd(counters[COUNTER_PIXEL_OFFSET], pixel_count, list_offset);
        cells[slot].list_offset = list_offset;
        segment_cells[segment] = slot;
        return;
    }

    let frames_untouched = cells[slot].frames_untouched + 1u;
    if (frames_untouched > settings.hash_grid_max_untouched_frames) {
        cells[slot] = (RTGIHashGridCell)0;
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
    if (pixel_cell.x == RTGI_HASH_GRID_INVALID_CELL) {
        return;
    }

    pixel_list[cells[pixel_cell.x].list_offset + pixel_cell.y] = half_pixel.x | (half_pixel.y << 16u);
}

// one thread per touched cell, the cell becomes the plain mean of its pixels' temporal result. large cells visit an
// even stride of their list with a start that rotates every frame
[[shader("compute")]]
[numthreads(64, 1, 1)]
func cs_blend(u32 segment : SV_DispatchThreadID, uniform RTGISettings settings) {
    if (segment >= counters[COUNTER_SEGMENT_COUNT]) {
        return;
    }

    let slot = segment_cells[segment];
    let pixel_count = cells[slot].pixel_count;
    let list_offset = cells[slot].list_offset;
    cells[slot].pixel_count = 0u;

    var sh_y_sum = f32x4(0.0);
    var co_cg_sum = f32x2(0.0);
    var sample_count_sum = 0.0;
    var valid_pixels = 0.0;
    let visit_count = min(pixel_count, RTGI_HASH_GRID_BLEND_MAX_PIXELS);
    let visit_stride = f32(pixel_count) / f32(max(visit_count, 1u));
    let visit_start = com::lowbias32(settings.frame_index ^ segment);
    for (u32 v = 0u; v < visit_count; v++) {
        let i = (u32(f32(v) * visit_stride) + visit_start) % pixel_count;
        let packed = pixel_list[list_offset + i];
        let load = u32x3(packed & 0xffffu, packed >> 16u, 0u);
        let sh_y = diffuse_image.Load(load);
        let co_cg = diffuse2_image.Load(load);
        let is_valid = and(all(isfinite(sh_y)), all(isfinite(co_cg)));
        let sample_count = max(rtgi_unpack_normal_count(sample_count_image.Load(load)), 0.0);
        sh_y_sum += select(is_valid, sh_y, f32x4(0.0));
        co_cg_sum += select(is_valid, co_cg, f32x2(0.0));
        sample_count_sum += select(is_valid, sample_count, 0.0);
        valid_pixels += f32(is_valid);
    }

    if (valid_pixels == 0.0) {
        return;
    }

    cells[slot].sh_y = sh_y_sum / valid_pixels;
    cells[slot].co_cg = co_cg_sum / valid_pixels;
    cells[slot].sample_count = max(sample_count_sum / valid_pixels, RTGI_HASH_GRID_MIN_STORED_SAMPLE_COUNT);
}
