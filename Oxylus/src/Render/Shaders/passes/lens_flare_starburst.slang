import common;
import gpu;
import scene;

[[vk::binding(0, 0)]] ConstantBuffer<Camera> camera;
[[vk::binding(1, 0)]] ConstantBuffer<LensFlareParams> params;
[[vk::binding(2, 0)]] StructuredBuffer<LensFlareSource> sources;
[[vk::binding(3, 0)]] Texture2D<f32> starburst_image;

static const u32 WAVELENGTH_COUNT = 8;
static const f32 MAX_WAVELENGTH_NM = 700.0;
static const f32 NEGLIGIBLE_IRRADIANCE = 1e-7;
static const f32 SQRT2 = 1.41421356;
// r11g11b10 tops out at 65000 and several flares can add into one texel
static const f32 MAX_RADIANCE = 16384.0;
static const f32x2 CORNERS[6] = {
    f32x2(0.0, 0.0), f32x2(1.0, 0.0), f32x2(0.0, 1.0),
    f32x2(1.0, 0.0), f32x2(1.0, 1.0), f32x2(0.0, 1.0),
};

// bin centres of 8 equal slices of 400 to 700 nm, linear sRGB weights from the cie 1931 2 degree fit by wyman, sloan and shirley 2013
static const f32 WAVELENGTHS_NM[WAVELENGTH_COUNT] = {
    418.75, 456.25, 493.75, 531.25, 568.75, 606.25, 643.75, 681.25,
};
static const f32x3 WEIGHTS[WAVELENGTH_COUNT] = {
    f32x3(0.024104, 0.000000, 0.218458),
    f32x3(0.014040, 0.000000, 0.656103),
    f32x3(0.000000, 0.153480, 0.125439),
    f32x3(0.000000, 0.487044, 0.000000),
    f32x3(0.203213, 0.349168, 0.000000),
    f32x3(0.526106, 0.010245, 0.000000),
    f32x3(0.215356, 0.000000, 0.000000),
    f32x3(0.017181, 0.000062, 0.000000),
};

struct VertexOutput {
    f32x4 position : SV_Position;
    f32x2 ndc;
    nointerpolation u32 source_index;
};

func texel_angle(f32 wavelength_nm) -> f32 {
    return params.starburst_size * wavelength_nm * 1e-6 / (4.0 * params.entrance_pupil_mm);
}

func grid_size() -> f32 {
    u32 width;
    u32 height;
    starburst_image.GetDimensions(width, height);
    return f32(width);
}

[[shader("vertex")]]
func vs_main(u32 vertex_id : SV_VertexID, u32 source_index : SV_InstanceID) -> VertexOutput {
    let source = sources[source_index];
    let half_tan = 0.5 * grid_size() * texel_angle(MAX_WAVELENGTH_NM) * SQRT2;
    let half_ndc = half_tan / params.tan_half_fov;
    let ndc_low = max(source.ndc - half_ndc, f32x2(-1.0));
    let ndc_high = min(source.ndc + half_ndc, f32x2(1.0));

    let peak = max(source.irradiance.x, max(source.irradiance.y, source.irradiance.z));
    let is_visible = source.is_active != 0 && peak > NEGLIGIBLE_IRRADIANCE && params.starburst_intensity > 0.0
        && all(ndc_low < ndc_high);

    let corner = lerp(ndc_low, ndc_high, CORNERS[vertex_id]);
    VertexOutput output;
    output.position = select(is_visible, f32x4(corner, 0.0, 1.0), f32x4(2.0, 2.0, 2.0, 1.0));
    output.ndc = corner;
    output.source_index = source_index;
    return output;
}

func load_texel(i32x2 texel, i32 size) -> f32 {
    let is_inside = all(texel >= 0) && all(texel < size);
    let safe_texel = clamp(texel, i32x2(0), i32x2(size - 1));
    return select(is_inside, starburst_image.Load(i32x3(safe_texel, 0)), 0.0);
}

// zero frequency sits on texel size / 2, so texel centres are integer coordinates
func sample_psf(f32x2 coordinate, i32 size) -> f32 {
    let base = floor(coordinate);
    let blend = coordinate - base;
    let origin = i32x2(base);
    let top = lerp(load_texel(origin, size), load_texel(origin + i32x2(1, 0), size), blend.x);
    let bottom = lerp(load_texel(origin + i32x2(0, 1), size), load_texel(origin + i32x2(1, 1), size), blend.x);
    return lerp(top, bottom, blend.y);
}

[[shader("fragment")]]
func fs_main(VertexOutput input) -> f32x4 {
    let source = sources[input.source_index];
    let size = grid_size();

    let ndc = input.ndc;
    let delta = (ndc - source.ndc) * params.tan_half_fov;
    let c = cos(params.blade_rotation);
    let s = sin(params.blade_rotation);
    let rotated = f32x2(c * delta.x + s * delta.y, -s * delta.x + c * delta.y);

    var result = f32x3(0.0);
    for (u32 i = 0; i < WAVELENGTH_COUNT; i++) {
        let angle = texel_angle(WAVELENGTHS_NM[i]);
        let coordinate = 0.5 * size + rotated / angle;
        result += WEIGHTS[i] * sample_psf(coordinate, i32(size)) / (angle * angle);
    }

    return f32x4(min(params.starburst_intensity * source.irradiance * result, MAX_RADIANCE), 0.0);
}
