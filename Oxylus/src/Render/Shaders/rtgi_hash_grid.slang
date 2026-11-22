#pragma once

// a cell is (cascade level, integer coord at that level's cell size, dominant axis normal bucket), the level follows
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

func rtgi_hash_grid_params(in RTGISettings settings) -> RTGIHashGridParams {
    RTGIHashGridParams params;
    params.level_scale = settings.hash_grid_pixel_width_per_distance * settings.hash_grid_cell_size_px;
    params.min_cell_size = settings.hash_grid_min_cell_size;
    return params;
}

func rtgi_hash_grid_min_cell_size(in RTGIHashGridParams params) -> f32 {
    return max(params.min_cell_size, 1.0e-4);
}

func rtgi_hash_grid_level(f32 distance, in RTGIHashGridParams params) -> u32 {
    let target_cell_size = distance * params.level_scale;
    let levels = ceil(log2(max(target_cell_size / rtgi_hash_grid_min_cell_size(params), 1.0)));
    return u32(min(levels, f32(RTGI_HASH_GRID_MAX_LEVEL)));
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

func rtgi_hash_grid_make_key(f32x3 position, f32x3 normal, f32x3 camera_position, in RTGIHashGridParams params)
    -> RTGIHashGridKey {
    RTGIHashGridKey key;
    // a grazing surface squashes its cells on screen below one half res row, the query never creates those, so the
    // pixel footprint along the surface stretches the distance by 1 / cos up to a cap
    let to_position = position - camera_position;
    let distance = length(to_position);
    let facing = abs(dot(normalize(normal), to_position)) / max(distance, 1.0e-6);
    let footprint_distance = distance / max(facing, 1.0 / RTGI_HASH_GRID_MAX_FOOTPRINT_STRETCH);
    key.level = rtgi_hash_grid_level(footprint_distance, params);
    key.coord = i32x3(floor(position / rtgi_hash_grid_cell_size(key.level, params)));
    key.normal_bucket = rtgi_hash_grid_normal_bucket(normal);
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
func rtgi_hash_grid_find<B : IArray<RTGIHashGridCell>>(B cells, in RTGIHashGridKey key) -> u32 {
    let slot_hash = rtgi_hash_grid_slot_hash(key);
    let checksum = rtgi_hash_grid_checksum(key);
    for (u32 probe = 0u; probe < RTGI_HASH_GRID_MAX_PROBES; probe++) {
        let slot = rtgi_hash_grid_probe_slot(slot_hash, probe);
        if (cells[slot].key == checksum) {
            return slot;
        }
    }

    return RTGI_HASH_GRID_INVALID_CELL;
}

// a level boundary can cut a cell down to a sliver no half res centre lands in, a full res pixel or ray hit there
// takes the coarser or finer cell around the same position instead
func rtgi_hash_grid_find_nearest_level<B : IArray<RTGIHashGridCell>>(
    B cells,
    f32x3 position,
    in RTGIHashGridKey key,
    in RTGIHashGridParams params
) -> u32 {
    let cell = rtgi_hash_grid_find(cells, key);
    if (cell != RTGI_HASH_GRID_INVALID_CELL) {
        return cell;
    }

    if (key.level < RTGI_HASH_GRID_MAX_LEVEL) {
        var parent = key;
        parent.level = key.level + 1u;
        parent.coord = key.coord >> 1;
        let parent_cell = rtgi_hash_grid_find(cells, parent);
        if (parent_cell != RTGI_HASH_GRID_INVALID_CELL) {
            return parent_cell;
        }
    }

    if (key.level == 0u) {
        return RTGI_HASH_GRID_INVALID_CELL;
    }

    var child = key;
    child.level = key.level - 1u;
    child.coord = i32x3(floor(position / rtgi_hash_grid_cell_size(child.level, params)));
    return rtgi_hash_grid_find(cells, child);
}

// concurrent inserters of one key claim empty slots in probe order, so they meet on the same slot. a hole opening
// between the scan and the claim can make a duplicate, which stops getting pixels and ages out
func rtgi_hash_grid_find_or_insert(
    RWStructuredBuffer<RTGIHashGridCell> cells,
    in RTGIHashGridKey key,
    out bool is_inserted
) -> u32 {
    is_inserted = false;
    let slot_hash = rtgi_hash_grid_slot_hash(key);
    let checksum = rtgi_hash_grid_checksum(key);
    var first_empty = RTGI_HASH_GRID_MAX_PROBES;
    for (u32 probe = 0u; probe < RTGI_HASH_GRID_MAX_PROBES; probe++) {
        let slot_key = cells[rtgi_hash_grid_probe_slot(slot_hash, probe)].key;
        if (slot_key == checksum) {
            return rtgi_hash_grid_probe_slot(slot_hash, probe);
        }

        first_empty = select(and(slot_key == 0u, first_empty == RTGI_HASH_GRID_MAX_PROBES), probe, first_empty);
    }

    for (u32 probe = first_empty; probe < RTGI_HASH_GRID_MAX_PROBES; probe++) {
        let slot = rtgi_hash_grid_probe_slot(slot_hash, probe);
        u32 previous_key = 0u;
        InterlockedCompareExchange(cells[slot].key, 0u, checksum, previous_key);
        if (or(previous_key == 0u, previous_key == checksum)) {
            is_inserted = previous_key == 0u;
            return slot;
        }
    }

    return RTGI_HASH_GRID_INVALID_CELL;
}
