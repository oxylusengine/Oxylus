import common;
import gpu;
import scene;

[[vk::binding(0, 0)]] StructuredBuffer<LensGhost> ghosts;
[[vk::binding(1, 0)]] StructuredBuffer<LensFlareSources> sources;
[[vk::binding(2, 0)]] Sampler sampler;

[[vk::push_constant]] LensFlareSettings C;

static const f32 GHOST_GAIN = 0.5;
static const f32 STARBURST_GAIN = 0.6;

struct VertexOutput {
    f32x4 position : SV_Position;
    // in half screen heights from the middle of the screen
    f32x2 screen;
    nointerpolation f32x2 light;
    nointerpolation f32x3 illuminance;
    // ~0 for the starburst
    nointerpolation u32 ghost_index;
};

func max_component(f32x3 v) -> f32 { return max(v.x, max(v.y, v.z)); }

func min_component(f32x3 v) -> f32 { return min(v.x, min(v.y, v.z)); }

func dispersed(f32x3 channels) -> f32x3 { return lerp(channels.ggg, channels, C.dispersion); }

[[shader("vertex")]]
VertexOutput vs_main(u32 vertex_id : SV_VertexID, u32 instance_id : SV_InstanceID) {
    VertexOutput output = (VertexOutput)0;

    // the first instance of a light is its starburst
    let source = sources[0].sources[instance_id / (C.ghost_count + 1)];
    let element = instance_id % (C.ghost_count + 1);
    let aspect = f32(C.extent.x) / f32(C.extent.y);

    var illuminance = source.illuminance;
    var low = f32x2(-aspect, -1.0);
    var high = f32x2(aspect, 1.0);
    if (element == 0) {
        illuminance *= C.starburst_intensity * STARBURST_GAIN / (C.starburst_radius * C.starburst_radius);
        low = max(low, source.position - C.starburst_radius);
        high = min(high, source.position + C.starburst_radius);
        output.ghost_index = ~0u;
    } else {
        let ghost = ghosts[element - 1];
        illuminance *= ghost.color * (C.ghost_intensity * GHOST_GAIN);
        output.ghost_index = element - 1;

        // light only gets through where every opening overlaps
        for (u32 i = 0; i < ghost.clip_count; i++) {
            let offset = dispersed(ghost.clips[i].offset);
            let radius = abs(dispersed(ghost.clips[i].radius));
            let x = source.position.x * offset;
            let y = source.position.y * offset;
            low = max(low, f32x2(min_component(x - radius), min_component(y - radius)));
            high = min(high, f32x2(max_component(x + radius), max_component(y + radius)));
        }
    }

    // too dim to see, and a big ghost covers the screen
    constexpr f32 MIN_BRIGHTNESS = 5e-4;
    if (max_component(illuminance) < MIN_BRIGHTNESS || any(low >= high)) {
        return output;
    }

    const f32x2 corners[6] = {
        f32x2(0.0, 0.0),
        f32x2(1.0, 0.0),
        f32x2(1.0, 1.0),
        f32x2(1.0, 1.0),
        f32x2(0.0, 1.0),
        f32x2(0.0, 0.0),
    };

    output.screen = lerp(low, high, corners[vertex_id % 6]);
    output.position = f32x4(output.screen / f32x2(aspect, 1.0), 0.5, 1.0);
    output.light = source.position;
    output.illuminance = illuminance;

    return output;
}

// 1 on the edge of the aperture
func aperture_distance(f32x2 position) -> f32 {
    let distance = length(position);
    if (C.aperture_blades < 3) {
        return distance;
    }

    let sector = TAU / f32(C.aperture_blades);
    let angle = atan2(position.y, position.x) - C.aperture_rotation;
    let nearest = angle - sector * floor(angle / sector + 0.5);
    return distance * lerp(cos(nearest) / cos(sector * 0.5), 1.0, C.aperture_roundness);
}

func ghost_brightness(VertexOutput input, LensGhost ghost, u32 channel) -> f32 {
    let front_radius = dispersed(ghost.clips[0].radius)[channel];
    let front_center = input.light * dispersed(ghost.clips[0].offset)[channel];
    let at_front = length(input.screen - front_center) / abs(front_radius);
    if (at_front >= 1.0) {
        return 0.0;
    }

    var distance = 0.0;
    var radius = 1.0;
    for (u32 i = 1; i < ghost.clip_count; i++) {
        let clip_radius = dispersed(ghost.clips[i].radius)[channel];
        let clip_center = input.light * dispersed(ghost.clips[i].offset)[channel];
        let at_clip = aperture_distance((input.screen - clip_center) / clip_radius);
        if (at_clip > distance) {
            distance = at_clip;
            radius = abs(clip_radius);
        }
    }

    // never sharper than the target it's drawn in, the lens has no reason to focus it either
    let softness = max(0.035, 3.0 / (radius * f32(C.extent.y)));
    let disc = 1.0 - smoothstep(1.0 - min(softness, 1.0), 1.0, distance);
    // spherical aberration piles light up along the rim
    let rim = lerp(0.45, 1.0, pow(saturate(distance), 4.0));
    return disc * rim * (1.0 - smoothstep(0.75, 1.0, at_front));
}

func starburst(VertexOutput input) -> f32x3 {
    let position = (input.screen - input.light) / C.starburst_radius;
    let c = cos(C.aperture_rotation);
    let s = sin(C.aperture_rotation);
    let uv = f32x2(c * position.x + s * position.y, c * position.y - s * position.x) * 0.5 + 0.5;
    return global_images[C.starburst_view_index].Sample(sampler, uv).rgb;
}

[[shader("fragment")]]
f32x4 fs_main(VertexOutput input) : SV_Target0 {
    if (input.ghost_index == ~0u) {
        return f32x4(starburst(input) * input.illuminance, 1.0);
    }

    let ghost = ghosts[input.ghost_index];
    let brightness = f32x3(
        ghost_brightness(input, ghost, 0),
        ghost_brightness(input, ghost, 1),
        ghost_brightness(input, ghost, 2));
    return f32x4(brightness * input.illuminance, 1.0);
}
