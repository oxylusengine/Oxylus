#pragma once

// a cell is (cascade level, integer coord at that level's cell size, dominant axis normal bucket). the level follows
// the surface footprint of a pixel so a cell covers about hash_grid_cell_size_px half res pixels at any distance and
// viewing angle
struct RTGIHashGridKey {
    i32x3 coord;
    u32 level;
    u32 normal_bucket;
};

struct RTGIHashGridParams {
    // target cell size per unit of distance, pixel_width_per_distance * cell_size_px
    f32 level_scale;
    f32 min_cell_size;
};

// near a level transition a lookup or a pixel also uses the neighbour level with probability p_other
struct RTGIHashGridLevelBlend {
    u32 primary;
    u32 other;
    f32 p_other;
};

// cell is the first cell found, RTGI_HASH_GRID_INVALID_CELL when nothing was found
struct RTGIHashGridSample {
    f32x4 sh_y;
    f32x2 co_cg;
    f32 sample_count;
    u32 cell;
    u32 level;
};

func rtgi_hash_grid_params(in RTGISettings settings) -> RTGIHashGridParams {
    RTGIHashGridParams params;
    params.level_scale = settings.hash_grid_pixel_width_per_distance * settings.hash_grid_cell_size_px;
    params.min_cell_size = settings.hash_grid_min_cell_size;
    return params;
}

func rtgi_hash_grid_min_cell_size(in RTGIHashGridParams params) -> f32 {
    return max(params.min_cell_size, 1.0e-4);
}

func rtgi_hash_grid_cell_size(u32 level, in RTGIHashGridParams params) -> f32 {
    return rtgi_hash_grid_min_cell_size(params) * f32(1u << level);
}

// dominant axis * 2 + sign, ties prefer x then y
func rtgi_hash_grid_normal_bucket(f32x3 normal) -> u32 {
    let a = abs(normal);
    let is_x = and(a.x >= a.y, a.x >= a.z);
    let is_y = a.y >= a.z;
    let axis = select(is_x, 0u, select(is_y, 1u, 2u));
    let component = select(is_x, normal.x, select(is_y, normal.y, normal.z));
    return axis * 2u + u32(component < 0.0);
}

// a grazing surface squashes its cells on screen below one half res row, so the pixel footprint along the surface
// stretches the distance by 1 / cos up to a cap
func rtgi_hash_grid_footprint_distance(f32x3 position, f32x3 normal, f32x3 camera_position) -> f32 {
    let to_position = position - camera_position;
    let distance = length(to_position);
    let facing = abs(dot(normalize(normal), to_position)) / max(distance, 1.0e-6);
    return distance / max(facing, 1.0 / RTGI_HASH_GRID_MAX_FOOTPRINT_STRETCH);
}

// l = log2(target cell size / min cell size) picks the primary level ceil(l). u in (0, 1] is 1 where the cell is as
// big as the target and the next coarser level is about to take over. p_other is 0.5 at a transition and falls to 0
// over RTGI_HASH_GRID_LEVEL_BLEND_WIDTH of u
func rtgi_hash_grid_level_blend(f32 footprint_distance, in RTGIHashGridParams params) -> RTGIHashGridLevelBlend {
    let target_ratio = footprint_distance * params.level_scale / rtgi_hash_grid_min_cell_size(params);
    let l = log2(max(target_ratio, 1.0));
    let ceil_l = ceil(l);
    let primary = u32(min(ceil_l, f32(RTGI_HASH_GRID_MAX_LEVEL)));
    let u = l - (ceil_l - 1.0);
    let p_up = select(
        primary < RTGI_HASH_GRID_MAX_LEVEL,
        0.5 * (1.0 - smoothstep(0.0, RTGI_HASH_GRID_LEVEL_BLEND_WIDTH, 1.0 - u)),
        0.0
    );
    let p_down = select(primary > 0u, 0.5 * (1.0 - smoothstep(0.0, RTGI_HASH_GRID_LEVEL_BLEND_WIDTH, u)), 0.0);
    let is_up = p_up >= p_down;
    let is_blending = and(target_ratio > 1.0, ceil_l <= f32(RTGI_HASH_GRID_MAX_LEVEL));

    RTGIHashGridLevelBlend blend;
    blend.primary = primary;
    blend.other = select(is_up, min(primary + 1u, RTGI_HASH_GRID_MAX_LEVEL), max(primary, 1u) - 1u);
    blend.p_other = select(is_blending, select(is_up, p_up, p_down), 0.0);
    return blend;
}

func rtgi_hash_grid_surface_blend(f32x3 position, f32x3 normal, f32x3 camera_position, in RTGIHashGridParams params)
    -> RTGIHashGridLevelBlend {
    return rtgi_hash_grid_level_blend(rtgi_hash_grid_footprint_distance(position, normal, camera_position), params);
}

func rtgi_hash_grid_key_at_level(f32x3 position, u32 normal_bucket, u32 level, in RTGIHashGridParams params)
    -> RTGIHashGridKey {
    RTGIHashGridKey key;
    key.level = level;
    key.coord = i32x3(floor(position / rtgi_hash_grid_cell_size(level, params)));
    key.normal_bucket = normal_bucket;
    return key;
}

func rtgi_hash_grid_hash_key(in RTGIHashGridKey key, u32 seed) -> u32 {
    var h = com::lowbias32(seed ^ u32(key.coord.x));
    h = com::lowbias32(h ^ u32(key.coord.y));
    h = com::lowbias32(h ^ u32(key.coord.z));
    return com::lowbias32(h ^ (key.level | (key.normal_bucket << 8u)));
}

// the slot hash picks the probe window, the checksum is what the slot stores as its key
func rtgi_hash_grid_slot_hash(in RTGIHashGridKey key) -> u32 {
    return rtgi_hash_grid_hash_key(key, 0x9E3779B9u);
}

// 0 marks an empty slot
func rtgi_hash_grid_checksum(in RTGIHashGridKey key) -> u32 {
    return max(rtgi_hash_grid_hash_key(key, 0x85EBCA6Bu), 1u);
}

func rtgi_hash_grid_probe_slot(u32 slot_hash, u32 probe) -> u32 {
    return (slot_hash + probe) & (RTGI_HASH_GRID_CAPACITY - 1u);
}

// freed cells leave holes in a probe window, so the whole window is scanned
func rtgi_hash_grid_find<K : IArray<u32>>(K keys, in RTGIHashGridKey key) -> u32 {
    let slot_hash = rtgi_hash_grid_slot_hash(key);
    let checksum = rtgi_hash_grid_checksum(key);
    for (u32 probe = 0u; probe < RTGI_HASH_GRID_MAX_PROBES; probe++) {
        let slot = rtgi_hash_grid_probe_slot(slot_hash, probe);
        if (keys[slot] == checksum) {
            return slot;
        }
    }

    return RTGI_HASH_GRID_INVALID_CELL;
}

// concurrent inserters of one key claim empty slots in probe order, so they meet on the same slot. a hole opening
// between the scan and the claim can make a duplicate, which stops getting pixels and ages out
func rtgi_hash_grid_find_or_insert(RWStructuredBuffer<u32> keys, in RTGIHashGridKey key, out bool is_inserted) -> u32 {
    is_inserted = false;
    let slot_hash = rtgi_hash_grid_slot_hash(key);
    let checksum = rtgi_hash_grid_checksum(key);
    var first_empty = RTGI_HASH_GRID_MAX_PROBES;
    for (u32 probe = 0u; probe < RTGI_HASH_GRID_MAX_PROBES; probe++) {
        let slot_key = keys[rtgi_hash_grid_probe_slot(slot_hash, probe)];
        if (slot_key == checksum) {
            return rtgi_hash_grid_probe_slot(slot_hash, probe);
        }

        first_empty = select(and(slot_key == 0u, first_empty == RTGI_HASH_GRID_MAX_PROBES), probe, first_empty);
    }

    for (u32 probe = first_empty; probe < RTGI_HASH_GRID_MAX_PROBES; probe++) {
        let slot = rtgi_hash_grid_probe_slot(slot_hash, probe);
        u32 previous_key = 0u;
        InterlockedCompareExchange(keys[slot], 0u, checksum, previous_key);
        if (or(previous_key == 0u, previous_key == checksum)) {
            is_inserted = previous_key == 0u;
            return slot;
        }
    }

    return RTGI_HASH_GRID_INVALID_CELL;
}

// a larger parent cell keeps none of its samples, its mean covered about 4x the surface
static const f32 RTGI_HASH_GRID_INIT_FROM_LARGER_SAMPLE_FRACTION = 0.0;
static const f32 RTGI_HASH_GRID_INIT_SAMPLE_FRACTION = 0.5;

func rtgi_hash_grid_init_consider(
    RWStructuredBuffer<u32> keys,
    RWStructuredBuffer<RTGIHashGridCell> cells,
    in RTGIHashGridKey key,
    inout u32 best_cell,
    inout f32 best_samples
) {
    let cell = rtgi_hash_grid_find(keys, key);
    if (cell == RTGI_HASH_GRID_INVALID_CELL) {
        return;
    }

    let samples = cells[cell].sample_count;
    let is_better = samples > best_samples;
    best_samples = select(is_better, samples, best_samples);
    best_cell = select(is_better, cell, best_cell);
}

// a new cell starts from the matching cell one level up or the 8 one level down with the most samples
func rtgi_hash_grid_init_from_neighbor_levels(
    RWStructuredBuffer<u32> keys,
    RWStructuredBuffer<RTGIHashGridCell> cells,
    u32 new_cell,
    in RTGIHashGridKey key
) {
    var best_cell = RTGI_HASH_GRID_INVALID_CELL;
    var best_samples = 0.0;
    if (key.level < RTGI_HASH_GRID_MAX_LEVEL) {
        var parent = key;
        parent.level = key.level + 1u;
        parent.coord = key.coord >> 1;
        rtgi_hash_grid_init_consider(keys, cells, parent, best_cell, best_samples);
    }

    // the parent goes first so a child only wins with more samples
    let parent_cell = best_cell;
    if (key.level > 0u) {
        var child = key;
        child.level = key.level - 1u;
        for (u32 i = 0u; i < 8u; i++) {
            child.coord = key.coord * 2 + i32x3(i32(i & 1u), i32((i >> 1u) & 1u), i32((i >> 2u) & 1u));
            rtgi_hash_grid_init_consider(keys, cells, child, best_cell, best_samples);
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

// the inserter or the toucher picked by the frame may write the sample, it rotates over the first 4 touches
func rtgi_hash_grid_is_sample_candidate(u32 touch_index, u32 cell, u32 frame_index, bool is_inserted) -> bool {
    return or(is_inserted, touch_index == (com::lowbias32(frame_index ^ cell) & 3u));
}

// candidates race for one claim per cell and frame, so a sample's position and normal come from one thread
func rtgi_hash_grid_try_write_sample(
    RWStructuredBuffer<RTGIHashGridCell> cells,
    u32 cell,
    f32x3 position,
    f32x3 normal
) {
    u32 previous_flags;
    InterlockedOr(cells[cell].flags, RTGI_HASH_GRID_CELL_SAMPLE_CLAIMED, previous_flags);
    if ((previous_flags & RTGI_HASH_GRID_CELL_SAMPLE_CLAIMED) != 0u) {
        return;
    }

    cells[cell].sample_position = position;
    cells[cell].sample_normal = com::compress_normal_32(normal);
    InterlockedOr(cells[cell].flags, RTGI_HASH_GRID_CELL_HAS_SAMPLE);
}

// lookups seed from the pixel or launch index and the frame, never from com::rand(), rtgi_trace depends on its order
func rtgi_hash_grid_seed(u32 index, u32 frame_index) -> u32 {
    return com::lowbias32(index ^ com::lowbias32(frame_index ^ 0x2C1B3C6Du));
}

func rtgi_hash_grid_tap_seed(u32 seed, u32 tap) -> u32 {
    return com::lowbias32(seed + tap * 0x9E3779B9u);
}

func rtgi_hash_grid_unorm(u32 h) -> f32 {
    return f32(h >> 8u) * (1.0 / 16777216.0);
}

func rtgi_hash_grid_pick_level(in RTGIHashGridLevelBlend blend, u32 tap_seed) -> u32 {
    let u = rtgi_hash_grid_unorm(com::lowbias32(tap_seed ^ 0x68E31DA4u));
    return select(u < blend.p_other, blend.other, blend.primary);
}

// the level the first tap of a jittered lookup with this seed uses, a caller that inserts there passes the cell back in
func rtgi_hash_grid_lookup_level(in RTGIHashGridLevelBlend blend, u32 seed) -> u32 {
    return rtgi_hash_grid_pick_level(blend, rtgi_hash_grid_tap_seed(seed, 0u));
}

// a 2d gaussian (box muller) in the surface plane, sigma RTGI_HASH_GRID_LOOKUP_SIGMA cells
func rtgi_hash_grid_jitter_offset(f32x3 normal, u32 tap_seed, f32 cell_size) -> f32x3 {
    let h1 = com::lowbias32(tap_seed ^ 0xB5297A4Du);
    let h2 = com::lowbias32(h1);
    let u1 = max(rtgi_hash_grid_unorm(h1), 1.0e-6);
    let angle = 2.0 * PI * rtgi_hash_grid_unorm(h2);
    let radius = sqrt(-2.0 * log(u1)) * RTGI_HASH_GRID_LOOKUP_SIGMA * cell_size;
    let basis = com::build_tangent_basis(normalize(normal));
    return (basis.tangent * cos(angle) + basis.bitangent * sin(angle)) * radius;
}

func rtgi_hash_grid_empty_sample() -> RTGIHashGridSample {
    RTGIHashGridSample result;
    result.sh_y = f32x4(0.0);
    result.co_cg = f32x2(0.0);
    result.sample_count = 0.0;
    result.cell = RTGI_HASH_GRID_INVALID_CELL;
    result.level = 0u;
    return result;
}

// the own cell at first_level, then at primary, then up to RTGI_HASH_GRID_LOOKUP_UP_LEVELS parents of primary. the
// first cell with samples wins. first_cell is the own cell at first_level when the caller already holds it
func rtgi_hash_grid_lookup_chain<K : IArray<u32>, C : IArray<RTGIHashGridCell>>(
    K keys,
    C cells,
    f32x3 position,
    u32 normal_bucket,
    u32 first_level,
    u32 first_cell,
    u32 primary,
    in RTGIHashGridParams params
) -> RTGIHashGridSample {
    var result = rtgi_hash_grid_empty_sample();
    for (u32 i = 0u; i < 2u + RTGI_HASH_GRID_LOOKUP_UP_LEVELS; i++) {
        let level = select(i == 0u, first_level, primary + i - 1u);
        if (level > RTGI_HASH_GRID_MAX_LEVEL) {
            break;
        }

        if (and(i > 0u, level == first_level)) {
            continue;
        }

        var cell = select(i == 0u, first_cell, RTGI_HASH_GRID_INVALID_CELL);
        if (cell == RTGI_HASH_GRID_INVALID_CELL) {
            cell = rtgi_hash_grid_find(keys, rtgi_hash_grid_key_at_level(position, normal_bucket, level, params));
        }

        if (cell == RTGI_HASH_GRID_INVALID_CELL) {
            continue;
        }

        let sample_count = cells[cell].sample_count;
        if (sample_count <= 0.0) {
            continue;
        }

        result.sh_y = cells[cell].sh_y;
        result.co_cg = cells[cell].co_cg;
        result.sample_count = sample_count;
        result.cell = cell;
        result.level = level;
        return result;
    }

    return result;
}

// deterministic, the own cell at the primary level and its parents
func rtgi_hash_grid_lookup_exact<K : IArray<u32>, C : IArray<RTGIHashGridCell>>(
    K keys,
    C cells,
    f32x3 position,
    f32x3 normal,
    f32x3 camera_position,
    in RTGIHashGridParams params
) -> RTGIHashGridSample {
    let blend = rtgi_hash_grid_surface_blend(position, normal, camera_position, params);
    return rtgi_hash_grid_lookup_chain(
        keys,
        cells,
        position,
        rtgi_hash_grid_normal_bucket(normal),
        blend.primary,
        RTGI_HASH_GRID_INVALID_CELL,
        blend.primary,
        params
    );
}

// every tap picks its level from the cascade blend and moves in the surface plane, the result is the mean of the taps
// that found a cell with samples. when none did, the exact chain from the first tap's level answers. own_cell is the
// cell at rtgi_hash_grid_lookup_level(blend, seed) when the caller already holds it
func rtgi_hash_grid_lookup_jittered<K : IArray<u32>, C : IArray<RTGIHashGridCell>>(
    K keys,
    C cells,
    f32x3 position,
    f32x3 normal,
    f32x3 camera_position,
    in RTGIHashGridParams params,
    u32 seed,
    u32 tap_count,
    u32 own_cell
) -> RTGIHashGridSample {
    let blend = rtgi_hash_grid_surface_blend(position, normal, camera_position, params);
    let normal_bucket = rtgi_hash_grid_normal_bucket(normal);

    var result = rtgi_hash_grid_empty_sample();
    var found = 0.0;
    for (u32 t = 0u; t < tap_count; t++) {
        let tap_seed = rtgi_hash_grid_tap_seed(seed, t);
        let level = rtgi_hash_grid_pick_level(blend, tap_seed);
        let offset = rtgi_hash_grid_jitter_offset(normal, tap_seed, rtgi_hash_grid_cell_size(level, params));
        let key = rtgi_hash_grid_key_at_level(position + offset, normal_bucket, level, params);
        let cell = rtgi_hash_grid_find(keys, key);
        if (cell == RTGI_HASH_GRID_INVALID_CELL) {
            continue;
        }

        let sample_count = cells[cell].sample_count;
        if (sample_count <= 0.0) {
            continue;
        }

        let is_first = result.cell == RTGI_HASH_GRID_INVALID_CELL;
        result.sh_y += cells[cell].sh_y;
        result.co_cg += cells[cell].co_cg;
        result.sample_count += sample_count;
        result.cell = select(is_first, cell, result.cell);
        result.level = select(is_first, level, result.level);
        found += 1.0;
    }

    if (found > 0.0) {
        result.sh_y /= found;
        result.co_cg /= found;
        result.sample_count /= found;
        return result;
    }

    return rtgi_hash_grid_lookup_chain(
        keys,
        cells,
        position,
        normal_bucket,
        rtgi_hash_grid_lookup_level(blend, seed),
        own_cell,
        blend.primary,
        params
    );
}

// the cell trace's i-th ray goes to a distinct candidate, an even stride over the list with a per frame rotation
func rtgi_hash_grid_trace_candidate(u32 trace_index, in RTGIHashGridCounters counters) -> u32 {
    let candidate_count = min(counters.candidate_count, RTGI_HASH_GRID_CAPACITY);
    return (trace_index * counters.trace_stride + counters.trace_rotation) % max(candidate_count, 1u);
}
