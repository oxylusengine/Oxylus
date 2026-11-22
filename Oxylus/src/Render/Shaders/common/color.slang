implementing common;

namespace com {
public constexpr static let REC709_TO_XYZ_MAT = f32x3x3(
    0.4124564, 0.3575761, 0.1804375,
    0.2126729, 0.7151522, 0.0721750,
    0.0193339, 0.1191920, 0.9503041
);
public func rec709_to_xyz(f32x3 color) -> f32x3 {
    return mul(REC709_TO_XYZ_MAT, color);
}

constexpr static let XYZ_TO_REC709_MAT = f32x3x3(
     3.2404542, -1.5371385, -0.4985314,
    -0.9692660,  1.8760108,  0.0415560,
     0.0556434, -0.2040259,  1.0572252
);
public func xyz_to_rec709(f32x3 color) -> f32x3 {
    return mul(XYZ_TO_REC709_MAT, color);
}

constexpr static let REC2020_TO_XYZ_MAT = f32x3x3(
    0.636958,  0.1446169, 0.168881,
    0.2627002, 0.6779981, 0.0593017,
    0.0,        0.0280727, 1.0609851
);
public func rec2020_to_xyz(f32x3 color) -> f32x3 {
    return mul(REC2020_TO_XYZ_MAT, color);
}

constexpr static let XYZ_TO_REC2020_MAT = f32x3x3(
     1.7166512, -0.3556708, -0.2533663,
    -0.6666844,  1.6164812,  0.0157685,
     0.0176399, -0.0427706,  0.9421031
);
public func xyz_to_rec2020(f32x3 color) -> f32x3 {
    return mul(XYZ_TO_REC2020_MAT, color);
}

public func xyz_to_Yxy(f32x3 color) -> f32x3 {
    f32 inv = 1.0 / dot(color, 1.0);
    return f32x3(color.y, color.xy * inv);
}

public func Yxy_to_xyz(f32x3 color) -> f32x3 {
    return f32x3(color.x * color.y / color.z, color.x, color.x * (1.0 - color.y - color.z) / color.z);
}

public func rec709_to_rec2020(f32x3 color) -> f32x3 {
    return xyz_to_rec2020(rec709_to_xyz(color));
}

public func rec2020_to_rec709(f32x3 color) -> f32x3 {
    return xyz_to_rec709(rec2020_to_xyz(color));
}

public func rec709_oetf(f32x3 color) -> f32x3 {
    bool3 mask = color < 0.018;
    f32x3 a = color * 4.5;
    f32x3 b = 1.099f * pow(color, 0.45) - 0.099;
    return select(mask, a, b);
}

public func rec709_eotf(f32x3 color) -> f32x3 {
    bool3 mask = color < 0.081;
    f32x3 a = color / 4.5f;
    f32x3 b = pow((color + 0.099f) / 1.099, 2.22);
    return select(mask, a, b);
}

public func linear_to_srgb(f32x3 color) -> f32x3 {
    return select(color < 0.0031308, 12.92 * color, 1.055 * pow(abs(color), 1.0 / 2.4) - 0.055);
}

public func srgb_to_linear(f32x3 color) -> f32x3 {
    return select(color < 0.04045, color / 12.92, pow(abs(color + 0.055) / 1.055, 2.4));
}

public func luminance(f32x3 color) -> f32 {
    return dot(color, f32x3(0.299, 0.587, 0.114));
}

public func rgb_to_ycocg(f32x3 rgb) -> f32x3 {
    return f32x3(
        0.25 * rgb.r + 0.5 * rgb.g + 0.25 * rgb.b,
        0.5 * rgb.r - 0.5 * rgb.b,
        -0.25 * rgb.r + 0.5 * rgb.g - 0.25 * rgb.b
    );
}

public func ycocg_to_rgb(f32x3 ycocg) -> f32x3 {
    return f32x3(
        ycocg.x + ycocg.y - ycocg.z,
        ycocg.x + ycocg.z,
        ycocg.x - ycocg.y - ycocg.z
    );
}

public func inferno(f32 t) -> f32x3 {
    let c0 = f32x3(0.0002189403691192265, 0.001651004631001012, -0.01948089843709184);
    let c1 = f32x3(0.1065134194856116, 0.5639564367884091, 3.932712388889277);
    let c2 = f32x3(11.60249308247187, -3.972853965665698, -15.9423941062914);
    let c3 = f32x3(-41.70399613139459, 17.43639888205313, 44.35414519872813);
    let c4 = f32x3(77.162935699427, -33.40235894210092, -81.80730925738993);
    let c5 = f32x3(-71.31942824499214, 32.62606426397723, 73.20951985803202);
    let c6 = f32x3(25.13112622477341, -12.24266895238567, -23.07032500287172);

    t = saturate(t);
    return c0 + t * (c1 + t * (c2 + t * (c3 + t * (c4 + t * (c5 + t * c6)))));
}

// hue in [0, 1)
public func hsv_to_rgb(f32x3 hsv) -> f32x3 {
    let k = (f32x3(5.0, 3.0, 1.0) + hsv.x * 6.0) % 6.0;
    return hsv.z - hsv.z * hsv.y * max(f32x3(0.0), min(k, min(4.0 - k, f32x3(1.0))));
}

}
