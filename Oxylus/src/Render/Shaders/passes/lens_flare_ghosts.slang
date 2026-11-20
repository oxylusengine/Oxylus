import common;
import gpu;
import scene;

[[vk::binding(0, 0)]] ConstantBuffer<Camera> camera;
[[vk::binding(1, 0)]] ConstantBuffer<LensFlareParams> params;
[[vk::binding(2, 0)]] StructuredBuffer<LensFlareGhost> ghosts;
[[vk::binding(3, 0)]] StructuredBuffer<LensFlareSource> sources;

static const f32 NEGLIGIBLE_RADIANCE = 1e-7;
static const f32 EDGE_PADDING_PX = 2.0;
// r11g11b10 tops out at 65000 and several flares can add into one texel
static const f32 MAX_RADIANCE = 16384.0;
static const f32x2 CORNERS[6] = {
    f32x2(0.0, 0.0), f32x2(1.0, 0.0), f32x2(0.0, 1.0),
    f32x2(1.0, 0.0), f32x2(1.0, 1.0), f32x2(0.0, 1.0),
};

struct VertexOutput {
    f32x4 position : SV_Position;
    f32x2 ndc;
    nointerpolation u32 source_index;
    nointerpolation u32 ghost_index;
};

func polygon_area_fraction() -> f32 {
    let n = f32(max(params.blade_count, 3u));
    return lerp(n * sin(2.0 * PI / n) / (2.0 * PI), 1.0, params.blade_roundness);
}

func entrance_area() -> f32 {
    let radius = 0.5 * params.entrance_pupil_mm;
    return PI * radius * radius * polygon_area_fraction();
}

func min_sensor_scale() -> f32 {
    let pixel_mm = 2.0 * params.tan_half_fov.y * abs(params.focal_length_mm) / camera.resolution.y;
    return 2.0 * pixel_mm / (0.5 * params.entrance_pupil_mm);
}

func effective_scale(f32x3 scale) -> f32x3 {
    return select(scale < 0.0, f32x3(-1.0), f32x3(1.0)) * max(abs(scale), f32x3(min_sensor_scale()));
}

func ghost_radiance(LensFlareGhost ghost, LensFlareSource source, f32x3 scale) -> f32x3 {
    let focal = params.focal_length_mm;
    return params.ghost_intensity * ghost.reflectance * source.irradiance * focal * focal
        / (entrance_area() * scale * scale);
}

[[shader("vertex")]]
func vs_main(u32 vertex_id : SV_VertexID, u32 instance_id : SV_InstanceID) -> VertexOutput {
    let source_index = instance_id / LENS_FLARE_MAX_GHOSTS;
    let ghost_index = instance_id % LENS_FLARE_MAX_GHOSTS;
    let source = sources[source_index];
    let ghost = ghosts[ghost_index];

    let scale = effective_scale(ghost.sensor_a);
    let radiance = ghost_radiance(ghost, source, scale);
    let peak = max(radiance.x, max(radiance.y, radiance.z));

    let sensor_to_ndc = 1.0 / (params.tan_half_fov * params.focal_length_mm);
    let radius = abs(scale) * params.front_radius_mm;
    let center_x = ghost.sensor_b * source.tan_angle.x;
    let center_y = ghost.sensor_b * source.tan_angle.y;
    let low_x = min(center_x.x - radius.x, min(center_x.y - radius.y, center_x.z - radius.z));
    let high_x = max(center_x.x + radius.x, max(center_x.y + radius.y, center_x.z + radius.z));
    let low_y = min(center_y.x - radius.x, min(center_y.y - radius.y, center_y.z - radius.z));
    let high_y = max(center_y.x + radius.x, max(center_y.y + radius.y, center_y.z + radius.z));

    let ndc_a = f32x2(low_x, low_y) * sensor_to_ndc;
    let ndc_b = f32x2(high_x, high_y) * sensor_to_ndc;
    let padding = EDGE_PADDING_PX * 2.0 / camera.resolution;
    let ndc_low = max(min(ndc_a, ndc_b) - padding, f32x2(-1.0));
    let ndc_high = min(max(ndc_a, ndc_b) + padding, f32x2(1.0));

    let is_visible = source.is_active != 0 && ghost_index < params.ghost_count && peak > NEGLIGIBLE_RADIANCE
        && all(ndc_low < ndc_high);

    let corner = lerp(ndc_low, ndc_high, CORNERS[vertex_id]);
    VertexOutput output;
    output.position = select(is_visible, f32x4(corner, 0.0, 1.0), f32x4(2.0, 2.0, 2.0, 1.0));
    output.ndc = corner;
    output.source_index = source_index;
    output.ghost_index = ghost_index;
    return output;
}

func coverage(f32 distance) -> f32 {
    return saturate(0.5 - distance / max(fwidth(distance), 1e-6));
}

func aperture_distance(f32x2 p) -> f32 {
    let n = f32(max(params.blade_count, 3u));
    let sector = 2.0 * PI / n;
    let angle = atan2(p.y, p.x) - params.blade_rotation;
    let folded = angle - sector * floor(angle / sector) - 0.5 * sector;
    let radius = length(p);
    let polygon = radius * cos(folded) - params.stop_radius_mm * cos(PI / n);
    let circle = radius - params.stop_radius_mm;
    return lerp(polygon, circle, params.blade_roundness);
}

[[shader("fragment")]]
func fs_main(VertexOutput input) -> f32x4 {
    let source = sources[input.source_index];
    let ghost = ghosts[input.ghost_index];

    let ndc = input.ndc;
    let sensor = ndc * params.tan_half_fov * params.focal_length_mm;
    let scale = effective_scale(ghost.sensor_a);
    let radiance = ghost_radiance(ghost, source, scale);

    var result = f32x3(0.0);
    for (u32 channel = 0; channel < 3; channel++) {
        let y = (sensor - ghost.sensor_b[channel] * source.tan_angle) / scale[channel];
        var mask = coverage(length(y) - params.front_radius_mm);
        for (u32 k = 0; k < ghost.crossing_count; k++) {
            let p = ghost.crossing_a[k][channel] * y + ghost.crossing_b[k][channel] * source.tan_angle;
            mask *= coverage(aperture_distance(p));
        }

        result[channel] = radiance[channel] * mask;
    }

    return f32x4(min(result, MAX_RADIANCE), 0.0);
}
