import argparse

import numpy as np

FOOTPRINT_KM = 100.0
RES = 256
SLICES = 32
MIN_SUN_SIN = 0.03
EDGE_FADE = 0.1
SUBSAMPLES = 2
PLANET_KM = 6360.0
H_MIN = 2.0
H_MAX = 8.0
SIGMA = 40.0


def span_exit(origin: np.ndarray, d: np.ndarray, radius: float) -> np.ndarray:
    t_mid = -np.sum(origin * d, axis=-1)
    closest = origin + d * t_mid[..., None]
    dist = np.linalg.norm(closest, axis=-1)
    half = np.sqrt(np.maximum((radius - dist) * (radius + dist), 0.0))
    return t_mid - half, t_mid + half, dist < radius


def make_sun(elevation_deg: float, azimuth_deg: float) -> np.ndarray:
    e, a = np.radians(elevation_deg), np.radians(azimuth_deg)
    return np.array([np.cos(e) * np.cos(a), np.sin(e), np.cos(e) * np.sin(a)])


def frame_center(cam_xz: np.ndarray, sun: np.ndarray) -> np.ndarray:
    texel = FOOTPRINT_KM / RES
    middle = np.array([cam_xz[0], PLANET_KM + 0.5 * (H_MIN + H_MAX), cam_xz[1]])
    near, far, hit = span_exit(middle, -sun, PLANET_KM + H_MIN)
    anchor = (middle - sun * near)[[0, 2]] if hit else cam_xz
    return np.floor(anchor / texel + 0.5) * texel


def start_points(xz: np.ndarray) -> np.ndarray:
    r = PLANET_KM + H_MIN
    n = np.linalg.norm(xz, axis=-1)
    y = np.sqrt(np.maximum((r - n) * (r + n), 0.0))
    return np.stack([xz[..., 0], y, xz[..., 1]], axis=-1)


def is_valid_start(start: np.ndarray, sun: np.ndarray) -> np.ndarray:
    return (start / np.linalg.norm(start, axis=-1, keepdims=True)) @ sun > MIN_SUN_SIN


class Medium:
    def __init__(self, rng: np.random.Generator, count: int = 12, spread_km: float = 80.0) -> None:
        radii = rng.uniform(0.5, 3.0, count)
        altitude = rng.uniform(H_MIN + radii, H_MAX - radii)
        xz = rng.uniform(-spread_km, spread_km, (count, 2))
        self.centers = np.stack([xz[:, 0], PLANET_KM + altitude, xz[:, 1]], axis=-1)
        self.radii = radii

    def inside(self, p: np.ndarray) -> np.ndarray:
        d = np.linalg.norm(p[..., None, :] - self.centers, axis=-1)
        return np.any(d < self.radii, axis=-1)

    def exact_tau(self, p: np.ndarray, sun: np.ndarray) -> np.ndarray:
        lo = np.maximum(span_exit(p, -sun, PLANET_KM + H_MIN)[0] * -1.0, 0.0)
        hi = np.maximum(span_exit(p, sun, PLANET_KM + H_MAX)[1], 0.0)
        lo = np.where(np.linalg.norm(p, axis=-1) < PLANET_KM + H_MIN, lo, 0.0)
        oc = p[:, None, :] - self.centers[None]
        b = oc @ sun
        c = np.sum(oc * oc, axis=-1) - self.radii**2
        disc = b * b - c
        root = np.sqrt(np.maximum(disc, 0.0))
        a = np.where(disc > 0, -b - root, 0.0)
        e = np.where(disc > 0, -b + root, 0.0)
        a = np.clip(a, lo[:, None], hi[:, None])
        e = np.clip(e, lo[:, None], hi[:, None])
        order = np.argsort(a, axis=1)
        a, e = np.take_along_axis(a, order, 1), np.take_along_axis(e, order, 1)
        reach = np.maximum.accumulate(e, axis=1)
        prev = np.concatenate([np.full((len(p), 1), -1e9), reach[:, :-1]], axis=1)
        length = np.maximum(e - np.maximum(a, prev), 0.0)
        return SIGMA * length.sum(axis=1)


def bake(medium: Medium, center: np.ndarray, sun: np.ndarray) -> np.ndarray:
    idx = (np.arange(RES) + 0.5) / RES
    gx, gz = np.meshgrid(idx, idx, indexing="ij")
    xz = center + (np.stack([gx, gz], axis=-1) - 0.5) * FOOTPRINT_KM
    start = start_points(xz)
    top = np.maximum(span_exit(start, sun, PLANET_KM + H_MAX)[1], 0.0)
    valid = is_valid_start(start, sun)
    heights = np.linspace(H_MIN, H_MAX, SLICES)
    dist = [np.maximum(span_exit(start, sun, PLANET_KM + h)[1], 0.0) for h in heights]
    vol = np.zeros((RES, RES, SLICES))
    tau = np.zeros((RES, RES))
    upper = top
    for k in range(SLICES - 1, 0, -1):
        lower = dist[k - 1]
        step = (upper - lower) / SUBSAMPLES
        seg = np.zeros((RES, RES))
        for s in range(SUBSAMPLES):
            seg += SIGMA * medium.inside(start + sun * (lower + (s + 0.5) * step)[..., None])
        tau = tau + seg * step
        upper = lower
        vol[..., k - 1] = tau
    return np.where(valid[..., None], vol, 0.0)


def trilinear(vol: np.ndarray, uvw: np.ndarray) -> np.ndarray:
    dims = np.array(vol.shape)
    t = np.clip(uvw, 0.0, 1.0) * dims - 0.5
    i0 = np.floor(t).astype(int)
    f = t - i0
    out = 0.0
    for dx in (0, 1):
        for dy in (0, 1):
            for dz in (0, 1):
                ix = np.clip(i0 + np.array([dx, dy, dz]), 0, dims - 1)
                w = np.prod(np.where(np.array([dx, dy, dz]) == 1, f, 1 - f), axis=-1)
                out = out + w * vol[ix[:, 0], ix[:, 1], ix[:, 2]]
    return out


def lookup(vol: np.ndarray, center: np.ndarray, sun: np.ndarray, p: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    near, far, hit = span_exit(p, -sun, PLANET_KM + H_MIN)
    start = p - sun * near[:, None]
    uv = (start[:, [0, 2]] - center) / FOOTPRINT_KM + 0.5
    edge = np.min(np.minimum(uv, 1 - uv), axis=1)
    x = np.clip(edge / EDGE_FADE, 0.0, 1.0)
    fade = x * x * (3 - 2 * x)
    usable = hit & is_valid_start(start, sun)
    h01 = np.clip((np.linalg.norm(p, axis=-1) - PLANET_KM - H_MIN) / (H_MAX - H_MIN), 0.0, 1.0)
    w = (h01 * (SLICES - 1) + 0.5) / SLICES
    tau = trilinear(vol, np.concatenate([np.clip(uv, 0, 1), w[:, None]], axis=1))
    return np.where(usable, tau * fade, 0.0), np.where(usable, edge > EDGE_FADE, False)


def random_points(rng: np.random.Generator, count: int, cam_xz: np.ndarray, half_km: float = 35.0) -> np.ndarray:
    xz = cam_xz + rng.uniform(-half_km, half_km, (count, 2))
    alt = np.where(rng.random(count) < 0.25, 0.0, rng.uniform(H_MIN, H_MAX, count))
    return np.stack([xz[:, 0], PLANET_KM + alt, xz[:, 1]], axis=-1)


def run_accuracy(seed: int) -> None:
    print("elev  covered  shadowed  med|dtau|  p90|dtau|  med|dT|   p90|dT|   frac(dT>0.1)")
    print("(stats over covered points with exact or volume tau > 0.1, i.e. points a cloud touches)")
    for elevation in (3.0, 10.0, 30.0, 70.0):
        rng = np.random.default_rng(seed)
        medium = Medium(rng)
        sun = make_sun(elevation, 37.0)
        cam = np.array([4.1, -2.3])
        center = frame_center(cam, sun)
        vol = bake(medium, center, sun)
        p = random_points(rng, 8000, cam)
        tau, covered = lookup(vol, center, sun, p)
        exact = medium.exact_tau(p, sun)
        touched = covered & ((exact > 0.1) | (tau > 0.1))
        dtau = np.abs(tau - exact)[touched]
        dt = np.abs(np.exp(-tau) - np.exp(-exact))[touched]
        all_bad = np.mean((np.abs(np.exp(-tau) - np.exp(-exact)) > 0.1)[covered])
        print(
            f"{elevation:4.0f}  {covered.mean():7.2f}  {touched.sum() / max(covered.sum(), 1):8.3f}  "
            f"{np.median(dtau):9.3f}  {np.percentile(dtau, 90):9.3f}  "
            f"{np.median(dt):7.4f}  {np.percentile(dt, 90):7.4f}  {np.mean(dt > 0.1):10.3f}"
            f"  (all covered: {all_bad:.4f})"
        )


def run_snapping(seed: int) -> None:
    rng = np.random.default_rng(seed)
    medium = Medium(rng)
    sun = make_sun(30.0, 37.0)
    texel = FOOTPRINT_KM / RES
    p = random_points(rng, 500, np.zeros(2), 20.0)
    base_cam = np.array([12.3, 5.1])
    results = []
    for shift in (np.zeros(2), np.array([0.05, -0.04]), np.array([texel, 0.0]), np.array([texel, 2 * texel])):
        cam = base_cam + shift
        center = frame_center(cam, sun)
        vol = bake(medium, center, sun)
        results.append(lookup(vol, center, sun, p)[0])
    print(f"snap: sub-texel camera move, max |diff| = {np.abs(results[1] - results[0]).max():.2e}")
    print(f"snap: whole-texel camera move, max |diff| = {np.abs(results[2] - results[0]).max():.2e}")
    print(f"snap: 1x2 texel camera move, max |diff| = {np.abs(results[3] - results[0]).max():.2e}")


def run_ground_column() -> None:
    rng = np.random.default_rng(1)
    medium = Medium(rng, count=1)
    medium.centers[0] = [3.0, PLANET_KM + 5.0, 2.0]
    medium.radii[0] = 2.0
    for elevation in (10.0, 30.0, 70.0):
        sun = make_sun(elevation, 120.0)
        cam = np.zeros(2)
        center = frame_center(cam, sun)
        vol = bake(medium, center, sun)
        ground = medium.centers[0] - sun * ((medium.centers[0][1] - PLANET_KM) / sun[1])
        tau, _ = lookup(vol, center, sun, ground[None])
        exact = medium.exact_tau(ground[None], sun)
        print(f"ground column at {elevation:4.0f} deg: volume tau = {tau[0]:.2f}, exact = {exact[0]:.2f} (diameter tau = {SIGMA * 4:.0f})")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--seed", type=int, default=7)
    args = parser.parse_args()
    run_accuracy(args.seed)
    run_snapping(args.seed)
    run_ground_column()


if __name__ == "__main__":
    main()
