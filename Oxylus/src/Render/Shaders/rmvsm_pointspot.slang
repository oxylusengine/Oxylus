import rmvsm;
import common;
import cull;

#include <defines.slang>

struct VSMMeshletInstance {
    u32 mesh_instance_index;
    u32 meshlet_index;
    u32 layer;
};

// `index` counts the meshlets as if every chunk was full
func vsm_load_meshlet_instance(StructuredBuffer<VSMMeshletChunk> chunks, u32 index) -> VSMMeshletInstance {
    let chunk = chunks[index / CULLING_MESHLET_COUNT];
    return { chunk.mesh_instance_index, chunk.first_meshlet + index % CULLING_MESHLET_COUNT, chunk.layer };
}

// the pages of a layer that miss a caster are taken away again by rmvsm_pointspot_drop_pages
func vsm_mark_incomplete(RWStructuredBuffer<u32> layer_incomplete_mask, u32 layer, i32 mip) -> void {
    __atomic_or(layer_incomplete_mask[layer], 1u << u32(mip), MemoryOrder::Relaxed);
}

func test_pointspot_pages(in ScreenAabb screen_aabb, Texture2DArray<u8> hpb, u32 layer, i32 mip) -> bool {
    let mip_table_size = VSM_POINT_SPOT_PAGE_TABLE_SIZE >> mip;
    let min_page = clamp(i32x2(screen_aabb.min.xy * f32(mip_table_size)), 0, mip_table_size - 1);
    let max_page = clamp(i32x2(screen_aabb.max.xy * f32(mip_table_size)), 0, mip_table_size - 1);

    // bound the occupancy lookup to 3x3 taps
    let page_span = max(max_page.x - min_page.x, max_page.y - min_page.y) + 1;
    let level = max(i32(ceil(log2(f32(page_span)))) - 1, 0);

    let level_min = min_page >> level;
    let level_max = max_page >> level;
    for (var y = level_min.y; y <= level_max.y; y++) {
        for (var x = level_min.x; x <= level_max.x; x++) {
            if (hpb.Load(i32x4(x, y, i32(layer), level)) != 0) {
                return true;
            }
        }
    }

    return false;
}

struct VSMPointSpotMip {
    i32 index;
    // in texels of the finest mip, what the filter and the bias are sized by. It grows with the footprint of the pixel
    // and not with the mip, so nothing about a shadow changes where the mip does
    f32 texel_length;
};

// how much of a mip is dithered into the next one
constexpr static f32 VSM_POINT_SPOT_TRANSITION_WIDTH = 0.25;

// marking and shading get the same mip for the same pixel
func vsm_pointspot_mip(f32x2 uv_a, f32x2 uv_b, f32 mip_bias, f32x2 pixel) -> VSMPointSpotMip {
    let texel_dist = distance(uv_a, uv_b) * f32(VSM_POINT_SPOT_VIRTUAL_SIZE);
    // negative where the finest mip is already coarser than the screen, so the bias takes nothing from there at first
    let mip = clamp(log2(max(texel_dist, 1e-3)) + mip_bias, 0.0, f32(VSM_POINT_SPOT_MIP_COUNT - 1));

    let coarse_weight = smoothstep(1.0 - VSM_POINT_SPOT_TRANSITION_WIDTH, 1.0, fract(mip));
    let noise = fract(52.9829189 * fract(dot(floor(pixel.yx) + 47.0, f32x2(0.06711056, 0.00583715))));
    let index = i32(mip) + (noise < coarse_weight ? 1 : 0);
    return { index, exp2(max(mip, f32(index))) };
}

func vsm_pointspot_page_coords(f32x2 uv, i32 mip) -> i32x2 {
    let clamped_uv = clamp(uv, 0.0, 0.99999);
    return i32x2(clamped_uv * f32(VSM_POINT_SPOT_PAGE_TABLE_SIZE >> mip));
}

func vsm_pointspot_load_depth(
    Texture2DArray<u32> page_tables,
    Texture2D<f32> physical_pages,
    i32 layer,
    i32 mip,
    f32x2 uv
) -> f32 {
    let clamped_uv = clamp(uv, 0.0, 0.99999);
    for (var m = mip; m < VSM_POINT_SPOT_MIP_COUNT; m++) {
        let page_coords = i32x2(clamped_uv * f32(VSM_POINT_SPOT_PAGE_TABLE_SIZE >> m));
        let page = VSMPageMetadata(page_tables.Load(i32x4(page_coords, layer, m)));
        if (page.is_backed()) {
            let physical_page_coords = page.get_physical_coords(VSM_PHYSICAL_PAGE_TABLE_SIZE, VSM_PAGE_SIZE);
            let virtual_texel_coord = i32x2(clamped_uv * f32(VSM_POINT_SPOT_VIRTUAL_SIZE >> m));
            let in_page_texel_coord = virtual_texel_coord % VSM_PAGE_SIZE;
            let physical_texel_coord = i32x2(physical_page_coords) * VSM_PAGE_SIZE + in_page_texel_coord;
            return physical_pages.Load(i32x3(physical_texel_coord, 0));
        }
    }

    return 1.0;
}

func vsm_sample_pointspot_shadow(
    in VSMPointSpotView view,
    i32 layer,
    in VSMPointSpotMip selected,
    Texture2DArray<u32> page_tables,
    Texture2D<f32> physical_pages,
    f32x3 world_pos,
    f32x3 flat_normal,
    f32x3 to_light_dir,
    f32 noise_rotation
) -> f32 {
    let mip = selected.index;
    let dist = distance(world_pos, view.light_position);

    let texel_uv = selected.texel_length / f32(VSM_POINT_SPOT_VIRTUAL_SIZE);
    let texel_world = 2.0 * dist * view.texel_world_scale * texel_uv;
    let n_dot_l = saturate(dot(flat_normal, to_light_dir));
    let receiver_offset = texel_world * (1.0 + 2.0 * (1.0 - n_dot_l));
    let receiver_pos = world_pos + flat_normal * receiver_offset;

    let center = view.project(receiver_pos);
    if (!center.valid) {
        return 1.0;
    }

    let bias_world = max(0.01, texel_world);
    let biased = view.project(receiver_pos + to_light_dir * bias_world);
    let reference_depth = biased.valid ? biased.depth : center.depth;

    let filter_radius_uv = texel_uv * 1.5;

    let clamped_center_uv = clamp(center.uv, 0.0, 0.99999);
    let center_page_coords = vsm_pointspot_page_coords(center.uv, mip);
    var resolved_mip = VSM_POINT_SPOT_MIP_COUNT;
    var resolved_physical_page = u32x2(0);
    for (var m = mip; m < VSM_POINT_SPOT_MIP_COUNT; m++) {
        let page_coords = i32x2(clamped_center_uv * f32(VSM_POINT_SPOT_PAGE_TABLE_SIZE >> m));
        let page = VSMPageMetadata(page_tables.Load(i32x4(page_coords, layer, m)));
        if (page.is_backed()) {
            resolved_mip = m;
            resolved_physical_page = page.get_physical_coords(VSM_PHYSICAL_PAGE_TABLE_SIZE, VSM_PAGE_SIZE);
            break;
        }
    }

    constexpr static i32 TAP_COUNT = 9;
    constexpr static f32 RING_STEP = 0.70710678118;
    var ring_sin = 0.0;
    var ring_cos = 0.0;
    sincos(noise_rotation, ring_sin, ring_cos);
    var ring_dir = f32x2(ring_cos, ring_sin);

    var lit = 0.0;
    for (var i = 0; i < TAP_COUNT; i++) {
        var tap_uv = center.uv;
        if (i > 0) {
            tap_uv += ring_dir * filter_radius_uv;
            ring_dir = f32x2(ring_dir.x - ring_dir.y, ring_dir.x + ring_dir.y) * RING_STEP;
        }

        var depth = 1.0;
        if (all(vsm_pointspot_page_coords(tap_uv, mip) == center_page_coords)) {
            if (resolved_mip < VSM_POINT_SPOT_MIP_COUNT) {
                let virtual_texel_coord = i32x2(clamp(tap_uv, 0.0, 0.99999) * f32(VSM_POINT_SPOT_VIRTUAL_SIZE >> resolved_mip));
                let physical_texel_coord = i32x2(resolved_physical_page) * VSM_PAGE_SIZE + virtual_texel_coord % VSM_PAGE_SIZE;
                depth = physical_pages.Load(i32x3(physical_texel_coord, 0));
            }
        } else {
            depth = vsm_pointspot_load_depth(page_tables, physical_pages, layer, mip, tap_uv);
        }

        lit += depth < reference_depth ? 0.0 : 1.0;
    }

    return lit / f32(TAP_COUNT);
}
