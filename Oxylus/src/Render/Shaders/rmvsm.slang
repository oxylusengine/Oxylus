//
// Resolution Matched Virtual Shadowmaps by Matěj Sakmary (https://github.com/MatejSakmary).
//
// This implementation is an amalgamation of multiple other RM/S VSM implementations:
// Mainly with improvements made by:
// - Jake Ryan (https://github.com/JuanDiegoMontoya),
// - J Stephano (https://ktstephano.github.io/rendering/stratusgfx/svsm),
// - LVSTRI (https://github.com/LVSTRI)
//

import common;
import scene;

public constexpr static i32 INVALID_COORDS = -1;

[Flags]
public enum VSMPageState : u32 {
    // when set, this page will be sampled and requires backing
    Visible,
    // when set, this page will need to be redrawn this frame
    Dirty,
    // when set, the entry is backed by a physical page
    Backed,
    // DEBUG: Is dynamically invalidated
    Invalidated,
    // DEBUG: Is allocation failed
    AllocationFailed,
};

public constexpr static u32 VSM_METADATA_BITS = 16u;
public constexpr static u32 VSM_METADATA_MASK = (1u << VSM_METADATA_BITS) - 1u;

public constexpr static u32 VSM_PAGE_PHYSICAL_ADDRESS_BITS = 16u;
public constexpr static u32 VSM_PAGE_PHYSICAL_ADDRESS_MASK = (1u << VSM_PAGE_PHYSICAL_ADDRESS_BITS) - 1u;

public struct VSMPageMetadata {
    public u32 data;

    [mutating]
    public __init(u32 data) {
        this.data = data;
    }

    [mutating]
    public func reset() -> void {
        this.data = 0;
    }

    public func is_visible() -> bool {
        return (this.data & VSMPageState.Visible) != 0;
    }

    [mutating]
    public func set_visible(bool v) -> void {
        // first we need to clear already set bit, and set the actual value we want
        this.data = (this.data & ~VSMPageState.Visible) | (VSMPageState.Visible * u32(v));
    }

    public func is_dirty() -> bool {
        return (this.data & VSMPageState.Dirty) != 0;
    }

    [mutating]
    public func set_dirty(bool v) -> void {
        this.data = (this.data & ~VSMPageState.Dirty) | (VSMPageState.Dirty * u32(v));
    }

    public func is_backed() -> bool {
        return (this.data & VSMPageState.Backed) != 0;
    }

    [mutating]
    public func set_backed(bool v) -> void {
        this.data = (this.data & ~VSMPageState.Backed) | (VSMPageState.Backed * u32(v));
    }

    public func is_invalidated() -> bool {
        return (this.data & VSMPageState.Invalidated) != 0;
    }

    [mutating]
    public func set_invalidated(bool v) -> void {
        this.data = (this.data & ~VSMPageState.Invalidated) | (VSMPageState.Invalidated * u32(v));
    }

    public func is_alloc_failed() -> bool {
        return (this.data & VSMPageState.AllocationFailed) != 0;
    }

    [mutating]
    public func set_alloc_failed(bool v) -> void {
        this.data = (this.data & ~VSMPageState.AllocationFailed) | (VSMPageState.AllocationFailed * u32(v));
    }

    public func get_physical_address() -> u32 {
        return this.data >> VSM_PAGE_PHYSICAL_ADDRESS_BITS;
    }

    public func get_physical_coords(i32 physical_image_size, i32 page_size) -> u32x2 {
        let physical_address = this.get_physical_address();
        let physical_page_count = physical_image_size / page_size;
        return u32x2(
            physical_address % physical_page_count,
            physical_address / physical_page_count
        );
    }

    [mutating]
    public func set_physical_address(u32 new_physical_address) -> void {
        this.data = (this.data & VSM_PAGE_PHYSICAL_ADDRESS_MASK) | ((new_physical_address & VSM_PAGE_PHYSICAL_ADDRESS_MASK) << 16u);
    }

    public func get_age() -> u32 {
        return (this.data >> VSM_PAGE_AGE_SHIFT) & VSM_PAGE_AGE_MAX;
    }

    // frames since the page was last visible, saturating
    [mutating]
    public func advance_age(bool was_visible) -> void {
        let age = select(was_visible, 0u, min(this.get_age() + 1u, VSM_PAGE_AGE_MAX));
        this.data = (this.data & ~(VSM_PAGE_AGE_MAX << VSM_PAGE_AGE_SHIFT)) | (age << VSM_PAGE_AGE_SHIFT);
    }
};

// the state flags use bits 0 to 4 and the physical address the top 16
public constexpr static u32 VSM_PAGE_AGE_SHIFT = 8u;
public constexpr static u32 VSM_PAGE_AGE_MAX = 0xffu;

public func vsm_eviction_bucket(u32 age) -> u32 {
    let high_bit = select(age == 0u, 0u, u32(firstbithigh(age)));
    return VSM_EVICTION_BUCKET_COUNT - 1u - min(high_bit, VSM_EVICTION_BUCKET_COUNT - 1u);
}

// the page table entry a physical page was last given to. It only counts while that entry is still backed
// and points back at the page, so whatever resets an entry frees its physical page without touching this
public constexpr static u32 VSM_PAGE_OWNER_NONE = ~0u;
public constexpr static u32 VSM_PAGE_OWNER_POINT_SPOT = 1u << 31u;

public struct VSMPageOwner {
    public i32x3 address;
    // -1 for directional pages
    public i32 mip;
    public bool is_valid;
};

public func vsm_pack_page_owner(in VSMAllocRequest request) -> u32 {
    let address = u32x3(request.page_table_address);
    if (request.mip < 0) {
        return (address.z << 12u) | ((address.y & 0x3fu) << 6u) | (address.x & 0x3fu);
    }

    return VSM_PAGE_OWNER_POINT_SPOT | (u32(request.mip) << 28u) | (address.z << 10u) | ((address.y & 0x1fu) << 5u) |
           (address.x & 0x1fu);
}

public func vsm_unpack_page_owner(u32 packed) -> VSMPageOwner {
    VSMPageOwner owner;
    owner.is_valid = packed != VSM_PAGE_OWNER_NONE;
    if ((packed & VSM_PAGE_OWNER_POINT_SPOT) != 0u) {
        owner.address = i32x3(i32(packed & 0x1fu), i32((packed >> 5u) & 0x1fu), i32((packed >> 10u) & 0x3ffffu));
        owner.mip = i32((packed >> 28u) & 0x7u);
    } else {
        owner.address = i32x3(i32(packed & 0x3fu), i32((packed >> 6u) & 0x3fu), i32((packed >> 12u) & 0xfffffu));
        owner.mip = -1;
    }

    return owner;
}

public constexpr static u32 VSM_DIRTY_TILE_COUNT = VSM_DIRTY_TILES_PER_SIDE * VSM_DIRTY_TILES_PER_SIDE;
public constexpr static u32 VSM_DIRTY_REGION_CLIPMAP = VSM_DIRTY_TILE_COUNT;
public constexpr static u32 VSM_DIRTY_CLIPMAP_BOUNDS_WORD = 2u;
public constexpr static u32 VSM_DIRTY_TILE_BOUNDS_WORD = 6u;
public constexpr static u32 VSM_DIRTY_CLIPMAP_STRIDE = VSM_DIRTY_TILE_BOUNDS_WORD + VSM_DIRTY_TILE_COUNT * 4u;
public constexpr static u32 VSM_DIRTY_MAX_PAGE = VSM_DIRTY_TILE_PAGES * VSM_DIRTY_TILES_PER_SIDE - 1u;

public constexpr static u32 VSM_PAGE_RECT_WORD_COUNT = 4u;

// page-local texel rects are stored as (last_texel - min_x, last_texel - min_y, max_x, max_y) so zero means empty and atomic max grows them
public func vsm_mark_page_rect(RWStructuredBuffer<u32> rects, u32 rect_word, u32x4 rect, u32 last_texel) -> void {
    __atomic_max(rects[rect_word + 0u], last_texel - rect.x, MemoryOrder::Relaxed);
    __atomic_max(rects[rect_word + 1u], last_texel - rect.y, MemoryOrder::Relaxed);
    __atomic_max(rects[rect_word + 2u], rect.z, MemoryOrder::Relaxed);
    __atomic_max(rects[rect_word + 3u], rect.w, MemoryOrder::Relaxed);
}

public func vsm_load_page_rect(StructuredBuffer<u32> rects, u32 rect_word, u32 last_texel) -> u32x4 {
    return u32x4(
        last_texel - rects[rect_word + 0u],
        last_texel - rects[rect_word + 1u],
        rects[rect_word + 2u],
        rects[rect_word + 3u]
    );
}

// inclusive page-local rect as x0 | y0 << 8 | x1 << 16 | y1 << 24
public func vsm_pack_page_rect(u32x4 rect) -> u32 {
    return rect.x | (rect.y << 8u) | (rect.z << 16u) | (rect.w << 24u);
}

public func vsm_unpack_page_rect(u32 packed) -> u32x4 {
    return (u32x4(packed) >> u32x4(0u, 8u, 16u, 24u)) & 0xffu;
}

// bounds are texel units in the virtual image, stored as (max_texel - min_x, max_texel - min_y, max_x, max_y) so zero means empty and atomic max grows them
public func vsm_dirty_tile_word(u32 clipmap_index, u32 tile_index, u32 component) -> u32 {
    return clipmap_index * VSM_DIRTY_CLIPMAP_STRIDE + VSM_DIRTY_TILE_BOUNDS_WORD + tile_index * 4u + component;
}

public func vsm_dirty_clipmap_word(u32 clipmap_index, u32 component) -> u32 {
    return clipmap_index * VSM_DIRTY_CLIPMAP_STRIDE + VSM_DIRTY_CLIPMAP_BOUNDS_WORD + component;
}

public func vsm_dirty_mask_word(u32 clipmap_index, u32 half_index) -> u32 {
    return clipmap_index * VSM_DIRTY_CLIPMAP_STRIDE + half_index;
}

public func vsm_dirty_region_word(u32 clipmap_index, u32 region, u32 component) -> u32 {
    return select(
        region == VSM_DIRTY_REGION_CLIPMAP,
        vsm_dirty_clipmap_word(clipmap_index, component),
        vsm_dirty_tile_word(clipmap_index, region, component)
    );
}

public func vsm_load_dirty_region_bounds(
    StructuredBuffer<u32> dirty_tiles,
    u32 clipmap_index,
    u32 region,
    u32 max_texel
) -> i32x4 {
    let raw = i32x4(
        i32(dirty_tiles[vsm_dirty_region_word(clipmap_index, region, 0u)]),
        i32(dirty_tiles[vsm_dirty_region_word(clipmap_index, region, 1u)]),
        i32(dirty_tiles[vsm_dirty_region_word(clipmap_index, region, 2u)]),
        i32(dirty_tiles[vsm_dirty_region_word(clipmap_index, region, 3u)])
    );
    return i32x4(i32(max_texel) - raw.x, i32(max_texel) - raw.y, raw.z, raw.w);
}

public func vsm_mark_dirty_virtual_texels(
    RWStructuredBuffer<u32> dirty_tiles,
    u32 clipmap_index,
    u32x2 virtual_page,
    u32x4 texel_rect,
    u32 max_texel
) -> void {
    let tile = virtual_page / VSM_DIRTY_TILE_PAGES;
    let tile_index = tile.y * VSM_DIRTY_TILES_PER_SIDE + tile.x;
    let mask_word = vsm_dirty_mask_word(clipmap_index, tile_index / 32u);
    __atomic_or(dirty_tiles[mask_word], 1u << (tile_index % 32u), MemoryOrder::Relaxed);

    let inverted_min = max_texel - texel_rect.xy;
    __atomic_max(dirty_tiles[vsm_dirty_tile_word(clipmap_index, tile_index, 0u)], inverted_min.x, MemoryOrder::Relaxed);
    __atomic_max(dirty_tiles[vsm_dirty_tile_word(clipmap_index, tile_index, 1u)], inverted_min.y, MemoryOrder::Relaxed);
    __atomic_max(dirty_tiles[vsm_dirty_tile_word(clipmap_index, tile_index, 2u)], texel_rect.z, MemoryOrder::Relaxed);
    __atomic_max(dirty_tiles[vsm_dirty_tile_word(clipmap_index, tile_index, 3u)], texel_rect.w, MemoryOrder::Relaxed);
    __atomic_max(dirty_tiles[vsm_dirty_clipmap_word(clipmap_index, 0u)], inverted_min.x, MemoryOrder::Relaxed);
    __atomic_max(dirty_tiles[vsm_dirty_clipmap_word(clipmap_index, 1u)], inverted_min.y, MemoryOrder::Relaxed);
    __atomic_max(dirty_tiles[vsm_dirty_clipmap_word(clipmap_index, 2u)], texel_rect.z, MemoryOrder::Relaxed);
    __atomic_max(dirty_tiles[vsm_dirty_clipmap_word(clipmap_index, 3u)], texel_rect.w, MemoryOrder::Relaxed);
}

public constexpr static f32 VSM_CLIPMAP_TRANSITION_WIDTH = 0.25;
// fog needs little shadow detail, and every page it marks comes out of the budget surfaces share
public constexpr static i32 VSM_VOLUME_CLIPMAP_BIAS = 2;

public struct VSMClipmapSelection {
    // what the filter and the bias are sized by, at least as long as a texel of the fine clipmap. It grows with the
    // footprint of the pixel and not with the clipmap, so nothing about a shadow changes where the clipmap does
    public f32 texel_length;
    public u32 fine_clipmap_index;
    public u32 coarse_clipmap_index;
    public f32 blend_weight;

    public __init(f32 texel_length, u32 fine_clipmap_index, u32 coarse_clipmap_index, f32 blend_weight) {
        this.texel_length = texel_length;
        this.fine_clipmap_index = fine_clipmap_index;
        this.coarse_clipmap_index = coarse_clipmap_index;
        this.blend_weight = blend_weight;
    }
};

public extension VSMContext {
    public func page_coords_virtual_to_wrapped(i32x2 virt_coords, i32x2 clipmap_offset) -> i32x2 {
        let bounds = i32x2(0, this.page_table_size - 1);
        if (any(virt_coords < bounds.x) || any(virt_coords > bounds.y)) {
            return i32x2(INVALID_COORDS);
        }

        let offset_coords = virt_coords + clipmap_offset;
        let wrapped_coords = com::mod(offset_coords, this.page_table_size);
        return i32x2(wrapped_coords);
    }

    public func page_rect_word(u32 clipmap_index, u32x2 wrapped_page) -> u32 {
        let table_size = u32(this.page_table_size);
        return ((clipmap_index * table_size + wrapped_page.y) * table_size + wrapped_page.x) * VSM_PAGE_RECT_WORD_COUNT;
    }

    public func last_page_texel() -> u32 {
        return u32(this.page_size) - 1u;
    }

    public func last_virtual_texel() -> u32 {
        return u32(this.virtual_extent) - 1u;
    }

    public func get_page_table_extent() -> u32x3 {
        return u32x3(this.page_table_size, this.page_table_size, this.clipmap_count);
    }

    public func get_physical_page_table_extent() -> u32x2 {
        return u32x2(this.physcial_page_table_size);
    }

    public func get_first_clipmap_texel_length() -> f32 {
        return (this.first_clipmap_width * 2.0) / this.virtual_extent;
    }

    public func intersect_pixel_ray_with_plane(
        in Camera camera,
        f32x2 uv,
        f32x3 plane_position,
        f32x3 plane_normal
    ) -> f32x3 {
        let ray_near = camera.unproject_uv(uv, 1.0);
        let ray_far = camera.unproject_uv(uv, 0.0);
        let ray_direction = normalize(ray_far - ray_near);
        let denominator = dot(plane_normal, ray_direction);
        let safe_denominator = denominator < 0.0
            ? min(denominator, -1e-5)
            : max(denominator, 1e-5);
        let distance_to_plane = dot(plane_normal, plane_position - ray_near) / safe_denominator;
        return ray_near + ray_direction * distance_to_plane;
    }

    // the finest clipmap that is good enough is this rounded up, below 0 even the first one is better than needed
    public func get_clipmap_level_f(
        in Camera camera,
        f32x2 uv,
        f32 depth,
        f32x3 flat_normal
    ) -> f32 {
        let center_position = camera.unproject_uv(uv, depth);
        let inv_resolution = 1.0 / camera.resolution;
        let uv_offset = inv_resolution * 0.5;

        let bottom_left = this.intersect_pixel_ray_with_plane(
            camera, uv + f32x2(-uv_offset.x, uv_offset.y), center_position, flat_normal
        );
        let bottom_right = this.intersect_pixel_ray_with_plane(
            camera, uv + f32x2(uv_offset.x, uv_offset.y), center_position, flat_normal
        );
        let top_left = this.intersect_pixel_ray_with_plane(
            camera, uv + f32x2(-uv_offset.x, -uv_offset.y), center_position, flat_normal
        );
        let top_right = this.intersect_pixel_ray_with_plane(
            camera, uv + f32x2(uv_offset.x, -uv_offset.y), center_position, flat_normal
        );

        let footprint_width = max(distance(bottom_left, bottom_right), distance(top_left, top_right));
        let footprint_height = max(distance(bottom_left, top_left), distance(bottom_right, top_right));
        // a texel per pixel by area. The long side alone is many times too coarse on ground that is seen at an angle
        let footprint_size = sqrt(footprint_width) * sqrt(footprint_height);
        let first_clipmap_texel_length = max(this.get_first_clipmap_texel_length(), 1e-5);
        let quality_level_f = log2(max(footprint_size, first_clipmap_texel_length * 1e-5) /
                                   first_clipmap_texel_length) + this.clipmap_selection_bias;

        let page_count = f32(this.page_table_size);
        let scale_ratio = (page_count - 2.0) / page_count;
        let safe_half_extent = max(this.first_clipmap_width * scale_ratio, 1e-5);
        let camera_distance = length(center_position - camera.position.xyz);
        let coverage_level_f = log2(max(camera_distance / safe_half_extent, 1e-5));

        return isfinite(quality_level_f) ? max(quality_level_f, coverage_level_f) : coverage_level_f;
    }

    // a point in the air has no screen footprint, so its clipmap follows distance alone. Volumetric fog marks pages and
    // samples them through this, so the two always agree on the level
    public func get_volume_clipmap_index(f32 camera_distance) -> i32 {
        let ratio = max(camera_distance / (0.5 * this.first_clipmap_width), 1.0);
        return clamp(i32(ceil(log2(ratio))) + VSM_VOLUME_CLIPMAP_BIAS, 0, this.clipmap_count - 1);
    }

    public func get_clipmap_selection(
        in Camera camera,
        f32x2 uv,
        f32 depth,
        f32x3 flat_normal
    ) -> VSMClipmapSelection {
        let level_f = this.get_clipmap_level_f(camera, uv, depth, flat_normal);
        let last_clipmap_index = this.clipmap_count - 1;
        let fine_clipmap_index = clamp(i32(ceil(level_f)), 0, last_clipmap_index);

        // blends before the next clipmap takes over, as this one may not reach any further than that
        var coarse_clipmap_index = fine_clipmap_index;
        var blend_weight = 0.0;
        let transition = 1.0 - (f32(fine_clipmap_index) - level_f) / VSM_CLIPMAP_TRANSITION_WIDTH;
        if (transition > 0.0 && fine_clipmap_index < last_clipmap_index) {
            coarse_clipmap_index = fine_clipmap_index + 1;
            blend_weight = smoothstep(0.0, 1.0, transition);
        }

        let texel_length = this.get_first_clipmap_texel_length() * exp2(clamp(level_f + 1.0, 0.0, f32(last_clipmap_index)));
        return VSMClipmapSelection(
            texel_length,
            u32(fine_clipmap_index),
            u32(coarse_clipmap_index),
            blend_weight
        );
    }

    public func get_clipmap_index(in Camera camera, f32x2 uv, f32 depth, f32x3 flat_normal) -> u32 {
        return this.get_clipmap_selection(camera, uv, depth, flat_normal).coarse_clipmap_index;
    }
};

public struct VirtualClipmapInfo {
    public f32x2 clip_uv;
    public f32 projected_depth;

    public __init(f32x2 clip_uv, f32 projected_depth) {
        this.clip_uv = clip_uv;
        this.projected_depth = projected_depth;
    }

    public func get_virt_coords(i32x2 page_table_extent) -> i32x2 {
        if (any(this.clip_uv < 0.0) | any(this.clip_uv > 1.0)) {
            return i32x2(INVALID_COORDS);
        }

        return i32x2(floor(this.clip_uv * f32x2(page_table_extent)));
    }
};

public extension VirtualClipmap {
    public func get_clipmap_info(f32x3 world_pos) -> VirtualClipmapInfo {
        let light_pos_h = mul(this.projection_view_mat, f32x4(world_pos, 1.0));
        let light_pos = light_pos_h.xyz / light_pos_h.w;
        let clip_uv = (light_pos.xy + 1.0) * 0.5;
        let projected_depth = light_pos_h.z / light_pos_h.w;

        return VirtualClipmapInfo(clip_uv, projected_depth);
    }
};

// point lights use six cube-face layers, spot layers follow, VPT mips are LODs

public func vsm_point_layer(i32 point_shadow_index, i32 face_index) -> i32 {
    return point_shadow_index * 6 + face_index;
}

public func vsm_spot_layer(i32 spot_shadow_index) -> i32 {
    return i32(VSM_SPOT_LAYER_OFFSET) + spot_shadow_index;
}

// {+X, -X, +Y, -Y, +Z, -Z}, must match the CPU face matrices
// dir points from the light to the shaded position
public func vsm_point_face_index(f32x3 dir) -> i32 {
    let a = abs(dir);
    let coord_index = a.x < a.y ? (a.y < a.z ? 2 : 1) : (a.x < a.z ? 2 : 0);
    return coord_index * 2 + (dir[coord_index] < 0.0 ? 1 : 0);
}

public struct VSMPointSpotProjection {
    public f32x2 uv;
    public f32 depth;
    public bool valid;
};

public extension VSMPointSpotView {
    public func project(f32x3 world_pos) -> VSMPointSpotProjection {
        let clip_pos = mul(this.projection_view, f32x4(world_pos, 1.0));
        VSMPointSpotProjection result;
        result.valid = clip_pos.w > 0.0;
        let ndc = clip_pos.xyz / max(clip_pos.w, 1e-20);
        result.uv = (ndc.xy + 1.0) * 0.5;
        result.depth = ndc.z;
        result.valid = result.valid && all(result.uv >= 0.0) && all(result.uv <= 1.0);
        return result;
    }
};

public func push_page_alloc_request(__ref VSMPageAllocator allocator, in VSMAllocRequest request) -> void {
    let index = __atomic_add(allocator.active_request_count, 1, MemoryOrder::AcquireRelease);
    if (index >= allocator.request_capacity) {
        return;
    }
    allocator.requests[index] = request;
}

public func push_dirty_physical_page(
    __ref VSMPageAllocator allocator,
    u32x2 physical_page_address,
    u32 packed_rect
) -> void {
    let index = __atomic_add(allocator.dirty_physical_page_count, 1, MemoryOrder::AcquireRelease);
    allocator.dirty_physical_page_coords[index] = physical_page_address;
    allocator.dirty_physical_page_rects[index] = packed_rect;
}

public func reserve_free_page_slots(__ref VSMPageAllocator allocator, u32 count) -> u32 {
    return __atomic_add(allocator.free_page_count, count, MemoryOrder::AcquireRelease);
}

public func pop_free_page_slots(__ref VSMPageAllocator allocator, u32 count) -> u32 {
    return __atomic_add(allocator.alloc_cursor, count, MemoryOrder::AcquireRelease);
}
