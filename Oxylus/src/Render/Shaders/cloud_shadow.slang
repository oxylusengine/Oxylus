module cloud_shadow;

import common;
import gpu;
import scene;
import clouds;

// a box aligned to the sun around the camera, u across the sun, v up across it and w toward it. every texel column is
// one sun ray and each slice stores the optical depth from there to the sun. slicing along the ray keeps a low sun as
// sharp as a high one, height slices ended up kilometres apart along it and banded. a far cascade holds the view and a
// near one at four times the resolution holds the clouds close enough for its 0.4 km columns to show as blocks in
// their shadows
public static const f32 CLOUD_SHADOW_FAR_RADIUS_KM = 50.0;
public static const f32 CLOUD_SHADOW_NEAR_RADIUS_KM = 12.0;
public static const u32 CLOUD_SHADOW_RESOLUTION = 256;
public static const u32 CLOUD_SHADOW_SLICES = 128;
public static const f32 CLOUD_SHADOW_EDGE_FADE = 0.1;
// the basis uses the up at the world origin so it never turns with the camera, this covers the tilt of a camera a few
// hundred km away
static const f32 CLOUD_SHADOW_MARGIN_KM = 2.0;

public struct CloudShadowFrame {
    // planet relative position of texel (0, 0) on slice 0
    public f32x3 corner;
    public f32x3 axis_u;
    public f32x3 axis_v;
    public f32x3 sun;
    public f32x3 texel_km;
    public f32 planet_radius;
    public f32 height_min_km;
    public f32 height_max_km;
};

public func cloud_shadow_height_range(ConstantBuffer<Clouds> clouds) -> f32x2 {
    var height_min = 1.0e9;
    var height_max = 0.0;
    for (u32 i = 0; i < clouds.layer_count; i++) {
        height_min = min(height_min, clouds.layers[i].layer_bottom_km);
        height_max = max(height_max, clouds.layers[i].layer_bottom_km + clouds.layers[i].layer_thickness_km);
    }

    return f32x2(height_min, max(height_max, height_min + 1.0e-3));
}

// the box holds every layer within radius_km of the camera. its size only depends on the sun so texels keep their size
// while the camera moves, and its corner snaps to whole texels so they stay put
public func cloud_shadow_frame(
    f32x3 camera_world_position,
    f32 planet_radius,
    f32x3 sun_direction,
    f32x2 height_range_km,
    f32 radius_km
) -> CloudShadowFrame {
    let up = f32x3(0.0, 1.0, 0.0);
    let across = cross(up, sun_direction);
    let axis_u = select(dot(across, across) > 1.0e-8, normalize(across), f32x3(1.0, 0.0, 0.0));
    let axis_v = cross(sun_direction, axis_u);

    let sin_elevation = abs(dot(sun_direction, up));
    let cos_elevation = sqrt(max(1.0 - sin_elevation * sin_elevation, 0.0));
    let sagitta = radius_km * radius_km / (2.0 * (planet_radius + height_range_km.x));
    let half_height = 0.5 * (height_range_km.y - height_range_km.x) + sagitta;
    let half_u = radius_km + CLOUD_SHADOW_MARGIN_KM;
    let half_v = radius_km * sin_elevation + half_height * cos_elevation + CLOUD_SHADOW_MARGIN_KM;
    let half_w = radius_km * cos_elevation + half_height * sin_elevation + CLOUD_SHADOW_MARGIN_KM;

    CloudShadowFrame frame;
    frame.axis_u = axis_u;
    frame.axis_v = axis_v;
    frame.sun = sun_direction;
    frame.texel_km = f32x3(
        2.0 * half_u / f32(CLOUD_SHADOW_RESOLUTION),
        2.0 * half_v / f32(CLOUD_SHADOW_RESOLUTION),
        2.0 * half_w / f32(CLOUD_SHADOW_SLICES - 1));
    frame.planet_radius = planet_radius;
    frame.height_min_km = height_range_km.x;
    frame.height_max_km = height_range_km.y;

    let camera_km = camera_world_position * CAMERA_SCALE_UNIT;
    let middle = normalize(f32x3(camera_km.x, planet_radius, camera_km.z))
        * (planet_radius + 0.5 * (height_range_km.x + height_range_km.y));
    let center = f32x3(dot(middle, axis_u), dot(middle, axis_v), dot(middle, sun_direction));
    let low = center - f32x3(half_u, half_v, half_w);
    let snapped = floor(low / frame.texel_km) * frame.texel_km + f32x3(0.5 * frame.texel_km.xy, 0.0);
    frame.corner = axis_u * snapped.x + axis_v * snapped.y + sun_direction * snapped.z;
    return frame;
}

// a point in texels, texel centres and slices at whole numbers
func cloud_shadow_coordinates(CloudShadowFrame frame, f32x3 p_rel) -> f32x3 {
    let offset = p_rel - frame.corner;
    return f32x3(dot(offset, frame.axis_u), dot(offset, frame.axis_v), dot(offset, frame.sun)) / frame.texel_km;
}

public func cloud_shadow_texel_point(CloudShadowFrame frame, u32x2 texel, f32 slice) -> f32x3 {
    return frame.corner + frame.axis_u * (f32(texel.x) * frame.texel_km.x)
        + frame.axis_v * (f32(texel.y) * frame.texel_km.y) + frame.sun * (slice * frame.texel_km.z);
}

struct CloudShadowColumn {
    f32x2 uv;
    f32 weight;
    f32 slice;
};

// the column through p and where p sits along it, the weight fades to 0 toward every face of the box
func cloud_shadow_column(CloudShadowFrame frame, f32x3 p_rel) -> CloudShadowColumn {
    let coordinates = cloud_shadow_coordinates(frame, p_rel);
    let uv = (coordinates.xy + 0.5) / f32(CLOUD_SHADOW_RESOLUTION);
    let along = coordinates.z / f32(CLOUD_SHADOW_SLICES - 1);
    let edge = min(min(min(uv.x, 1.0 - uv.x), min(uv.y, 1.0 - uv.y)), min(along, 1.0 - along));

    CloudShadowColumn column;
    column.uv = saturate(uv);
    column.weight = smoothstep(0.0, CLOUD_SHADOW_EDGE_FADE, edge);
    column.slice = clamp(coordinates.z, 0.0, f32(CLOUD_SHADOW_SLICES - 1));
    return column;
}

// how far p has to move toward the sun to be fully inside the volume, 0 unless it is past the face away from the sun
public func cloud_shadow_approach_km(CloudShadowFrame frame, f32x3 p_rel) -> f32 {
    let slice = dot(p_rel - frame.corner, frame.sun) / frame.texel_km.z;
    return max(CLOUD_SHADOW_EDGE_FADE * f32(CLOUD_SHADOW_SLICES - 1) - slice, 0.0) * frame.texel_km.z;
}

// how far along the sun p is from the next slice toward it, 0 on a slice
public func cloud_shadow_next_slice_km(CloudShadowFrame frame, f32x3 p_rel) -> f32 {
    let slice = cloud_shadow_coordinates(frame, p_rel).z;
    return (ceil(slice) - slice) * frame.texel_km.z;
}

// optical depth at a point on a slice, its four columns blended as transmittance, and the weight of the volume there
public func cloud_shadow_slice_optical_depth(Texture3D<f32> volume, CloudShadowFrame frame, f32x3 p_rel) -> f32x2 {
    let column = cloud_shadow_column(frame, p_rel);
    let position = column.uv * f32(CLOUD_SHADOW_RESOLUTION) - 0.5;
    let base = i32x2(floor(position));
    let slice = i32(round(column.slice));
    let depths = f32x4(
        cloud_shadow_load(volume, base, slice),
        cloud_shadow_load(volume, base + i32x2(1, 0), slice),
        cloud_shadow_load(volume, base + i32x2(0, 1), slice),
        cloud_shadow_load(volume, base + i32x2(1, 1), slice));
    let transmittance = cloud_shadow_bilinear(exp(-depths), position - f32x2(base));
    return f32x2(-log(max(transmittance, 1.0e-30)), column.weight);
}

func cloud_shadow_slice_w(f32 slice) -> f32 {
    return (slice + 0.5) / f32(CLOUD_SHADOW_SLICES);
}

// optical depth from p to the sun through every layer. a point under the clouds reads where its sun ray enters the
// lowest one, which is the cloud shadow on the ground
public func cloud_shadow_optical_depth(Texture3D<f32> volume, Sampler linear_clamp, CloudShadowFrame frame, f32x3 p_rel) -> f32 {
    let entry = ray_sphere_span(p_rel, frame.sun, frame.planet_radius + frame.height_min_km);
    let is_below = length(p_rel) < frame.planet_radius + frame.height_min_km && entry.y > 0.0;
    let column = cloud_shadow_column(frame, p_rel + frame.sun * select(is_below, entry.y, 0.0));
    return column.weight * volume.SampleLevel(linear_clamp, f32x3(column.uv, cloud_shadow_slice_w(column.slice)), 0.0);
}

public struct CloudShadowSegment {
    // the slices below and above p in the four columns nearest it, and p's bilinear weights between them
    public f32x4 lower_depths;
    public f32x4 upper_depths;
    public f32x2 blend;
    public f32 down_km;
    public f32 up_km;
    // how much of the volume to trust, 0 outside it
    public f32 weight;
};

func cloud_shadow_load(Texture3D<f32> volume, i32x2 texel, i32 slice) -> f32 {
    let clamped = clamp(texel, i32x2(0), i32x2(i32(CLOUD_SHADOW_RESOLUTION) - 1));
    return volume.Load(i32x4(clamped, clamp(slice, 0, i32(CLOUD_SHADOW_SLICES) - 1), 0));
}

// one column's optical depth at the slice below p and the one above it
func cloud_shadow_column_slices(Texture3D<f32> volume, i32x2 texel, i32 lower) -> f32x2 {
    return f32x2(cloud_shadow_load(volume, texel, lower), cloud_shadow_load(volume, texel, lower + 1));
}

public func cloud_shadow_bilinear(f32x4 values, f32x2 blend) -> f32 {
    return lerp(lerp(values.x, values.y, blend.x), lerp(values.z, values.w, blend.x), blend.y);
}

// the two slices around p in the nearest four columns read exactly, and how far p sits from each along the sun. the
// caller splits each column's gap the way its own taps split p's and blends the columns as transmittance
public func cloud_shadow_segment(Texture3D<f32> volume, CloudShadowFrame frame, f32x3 p_rel) -> CloudShadowSegment {
    let column = cloud_shadow_column(frame, p_rel);
    let lower = min(floor(column.slice), f32(CLOUD_SHADOW_SLICES - 2));
    let f = saturate(column.slice - lower);
    let position = column.uv * f32(CLOUD_SHADOW_RESOLUTION) - 0.5;
    let base = i32x2(floor(position));
    let blend = position - f32x2(base);
    let slice = i32(lower);

    let c00 = cloud_shadow_column_slices(volume, base, slice);
    let c10 = cloud_shadow_column_slices(volume, base + i32x2(1, 0), slice);
    let c01 = cloud_shadow_column_slices(volume, base + i32x2(0, 1), slice);
    let c11 = cloud_shadow_column_slices(volume, base + i32x2(1, 1), slice);

    CloudShadowSegment segment;
    segment.lower_depths = f32x4(c00.x, c10.x, c01.x, c11.x);
    segment.upper_depths = f32x4(c00.y, c10.y, c01.y, c11.y);
    segment.blend = blend;
    segment.down_km = f * frame.texel_km.z;
    segment.up_km = (1.0 - f) * frame.texel_km.z;
    segment.weight = column.weight;
    return segment;
}
