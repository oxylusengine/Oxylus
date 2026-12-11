#pragma once

// of the pattern from the middle of the starburst to its edge, in green
static const f32 STARBURST_RINGS = 64.0;
static const f32x2 STARBURST_WAVELENGTHS = f32x2(0.4, 0.7);
static const f32 STARBURST_GREEN = 0.55;
// the pattern shrinks with the wavelength, so its edge in violet is past the edge in green
static const f32 STARBURST_APERTURE_SPAN = STARBURST_GREEN / STARBURST_WAVELENGTHS.x;
