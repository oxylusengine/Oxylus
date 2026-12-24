module screen_effects;

import common;
import gpu;
import scene;

import lens;

func interleaved_gradient_noise(f32x2 p) -> f32 {
    return frac(52.9829189 * frac(dot(p, f32x2(0.06711056, 0.00583715))));
}

// triangular noise one 8-bit step wide, in the encoded space the target quantizes in, so graded gradients don't band
func dither_to_8bit(f32x3 color, f32x2 pixel) -> f32x3 {
    let noise = interleaved_gradient_noise(pixel) + interleaved_gradient_noise(pixel + f32x2(47.0, 17.0)) - 1.0;
    let encoded = com::linear_to_srgb(max(color, 0.0)) + noise / 255.0;
    return com::srgb_to_linear(max(encoded, 0.0));
}

// what lies on the screen instead of being in the scene, over a tonemapped color. `position` is the SV_Position of the
// pixel. Only for the pass that writes the target, nothing that looks for edges may run after it
public func apply_screen_effects(f32x3 tonemapped, f32x2 position, i32x2 screen_size, u32 scene_flags, PostProcessSettings settings) -> f32x3 {
    var color = tonemapped;

    if ((scene_flags & SceneFlags::HasFilmGrain) != 0) {
        FfxLensApplyFilmGrain(i32x2(position),
        color,
        settings.film_grain_scale,
        settings.film_grain_amount,
        settings.film_grain_seed);
    }

    if ((scene_flags & SceneFlags::HasLetterbox) != 0) {
        let screen_aspect = f32(screen_size.x) / max(f32(screen_size.y), 1.0);
        let target_aspect = settings.letterbox_aspect;
        // fraction of the screen height one bar covers
        let bar = saturate(target_aspect > 0.0
            ? saturate(0.5 * (1.0 - screen_aspect / target_aspect)) * settings.letterbox_amount
            : settings.letterbox_amount * 0.5);

        // how much of the pixel is left open, so a bar doesn't crawl while it animates
        let from_edge = min(position.y, f32(screen_size.y) - position.y);
        let inside = saturate(from_edge - bar * f32(screen_size.y) + 0.5);
        color = lerp(settings.letterbox_color, color, inside);
    }

    // last, so it covers the bars too
    if ((scene_flags & SceneFlags::HasScreenFade) != 0) {
        color = lerp(color, settings.fade_color, saturate(settings.fade_amount));
    }

    return dither_to_8bit(color, position);
}
