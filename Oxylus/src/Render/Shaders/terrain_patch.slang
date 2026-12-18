import common;
import gpu;
import scene;
import cull;

#include <defines.slang>

public struct TerrainPatchBounds {
    public f32x3 center;
    public f32x3 extent;
};

public func terrain_patch_coord(in TerrainData terrain, u32 patch_index) -> u32x2 {
    return u32x2(patch_index % terrain.patch_count.x, patch_index / terrain.patch_count.x);
}

public func terrain_patch_bounds(in TerrainData terrain, in Image2D<f32x2> patch_minmax, u32x2 patch)
    -> TerrainPatchBounds {
    let corner_min = terrain.patch_corner(patch, u32x2(0, 0));
    let corner_max = terrain.patch_corner(patch, u32x2(1, 1));
    let heights = patch_minmax.Load(i32x3(i32(patch.x), i32(patch.y), 0));

    TerrainPatchBounds bounds;
    bounds.center = f32x3(
        (corner_min.x + corner_max.x) * 0.5,
        terrain.decode_height((heights.x + heights.y) * 0.5),
        (corner_min.y + corner_max.y) * 0.5
    );
    bounds.extent = f32x3(
        corner_max.x - corner_min.x,
        max(terrain.height_scale * (heights.y - heights.x), 1e-3),
        corner_max.y - corner_min.y
    );

    return bounds;
}

// a patch is a cluster like any meshlet, the early pass keeps what last frame saw and the late pass tests everything
// against the hiz the early pass left
public func is_terrain_patch_visible(
    in TerrainPatchBounds bounds,
    in CullCamera camera,
    u32 cull_flags,
    bool was_visible,
    in Image2D<f32> hiz_image,
    in Sampler hiz_sampler
) -> bool {
    var visible = HAS_FLAG(cull_flags, CullFlag.LatePass) ? true : was_visible;
    visible = visible && test_frustum(camera.projection_view, bounds.center, bounds.extent);

    if (HAS_FLAG(cull_flags, CullFlag.LatePass) && visible) {
        if (let screen_aabb = project_aabb(camera.projection_view, camera.near_clip, bounds.center, bounds.extent)) {
            visible = !test_occlusion(screen_aabb, hiz_image, hiz_sampler);
        }
    }

    return visible;
}

// how many segments a patch edge is worth on screen, symmetric in its ends so both patches on it agree
public func terrain_edge_tessellation(in TerrainData terrain, in Camera camera, f32x3 p0, f32x3 p1) -> f32 {
    let center = (p0 + p1) * 0.5;
    let radius = distance(p0, p1) * 0.5;
    let view_distance = max(distance(center, camera.position.xyz) - radius, camera.near_clip);
    let projection_scale = camera.resolution.y * 0.5 / tan(radians(camera.fov) * 0.5);
    let projected_pixels = 2.0 * radius * projection_scale / view_distance;

    return clamp(projected_pixels / terrain.target_edge_pixels, 1.0, terrain.max_tessellation);
}
