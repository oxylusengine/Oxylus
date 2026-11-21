#!/usr/bin/env python3
import argparse
import re
import struct
import sys
from dataclasses import dataclass
from pathlib import Path

import numpy as np

MAGIC = b"OXMS"
VERSION = 1
DEFAULT_OUT = "Oxylus/src/Render/Shaders/cloud_ms_weights.slang"
OUTPUT_NAMES = ["f_sun", "f_sky"]


@dataclass
class Dataset:
    features: np.ndarray
    targets: np.ndarray
    groups: np.ndarray


@dataclass
class Model:
    weights: list[np.ndarray]
    biases: list[np.ndarray]
    activation: str
    outputs: list[str]


def read_dataset(path: Path) -> Dataset:
    with open(path, "rb") as f:
        header = f.read(20)
        magic, version, feature_count, target_count, record_count = struct.unpack("<4sIIII", header)
        if magic != MAGIC or version != VERSION:
            raise ValueError(f"{path}: bad magic or version {magic!r} {version}")
        width = feature_count + target_count + 1
        data = np.fromfile(f, dtype="<f4", count=record_count * width)
    if data.size != record_count * width:
        raise ValueError(f"{path}: truncated, expected {record_count} records")
    data = data.reshape(record_count, width)
    return Dataset(
        features=np.ascontiguousarray(data[:, :feature_count]),
        targets=np.ascontiguousarray(data[:, feature_count : feature_count + target_count]),
        groups=np.rint(data[:, -1]).astype(np.int64),
    )


def read_datasets(paths: list[Path]) -> Dataset:
    parts = [read_dataset(p) for p in paths]
    for path, part in zip(paths, parts):
        if part.features.shape[1] != parts[0].features.shape[1] or part.targets.shape[1] != parts[0].targets.shape[1]:
            raise ValueError(f"{path}: F/T differ from {paths[0]}")
    return Dataset(
        features=np.concatenate([p.features for p in parts]),
        targets=np.concatenate([p.targets for p in parts]),
        groups=np.concatenate([p.groups for p in parts]),
    )


def to_network_targets(ds: Dataset) -> Dataset:
    sky, ground = ds.targets[:, 1].astype(np.float64), ds.targets[:, 2].astype(np.float64)
    is_valid = sky + ground > 0.0
    fraction = sky[is_valid] / (sky[is_valid] + ground[is_valid])
    targets = np.stack([ds.targets[is_valid, 0], fraction], axis=1).astype(np.float32)
    return Dataset(ds.features[is_valid], targets, ds.groups[is_valid])


def write_dataset(path: Path, ds: Dataset) -> None:
    n, f = ds.features.shape
    t = ds.targets.shape[1]
    records = np.concatenate([ds.features, ds.targets, ds.groups[:, None].astype(np.float32)], axis=1)
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "wb") as fh:
        fh.write(struct.pack("<4sIIII", MAGIC, VERSION, f, t, n))
        fh.write(records.astype("<f4").tobytes())


def synthetic_dataset(count: int, seed: int) -> Dataset:
    rng = np.random.default_rng(seed)
    group_count = 200
    groups = rng.integers(0, group_count, size=count)
    density = rng.uniform(0.3, 2.0, size=(group_count, 1))
    around_base = rng.uniform(0.0, 3.0, size=(group_count, 6)) * density
    around = np.clip(around_base[groups] + rng.normal(0.0, 0.3, size=(count, 6)), 0.0, None)
    steps = np.abs(rng.normal(0.0, 0.5, size=(count, 6))) * density[groups]
    sun = np.cumsum(steps, axis=1) + rng.uniform(0.0, 0.5, size=(count, 1))
    up = np.clip(rng.uniform(0.0, 3.0, size=(group_count, 2))[groups] + rng.normal(0.0, 0.2, (count, 2)), 0, None)
    down = np.clip(rng.uniform(0.0, 3.0, size=(group_count, 2))[groups] + rng.normal(0.0, 0.2, (count, 2)), 0, None)
    cos_vs = rng.uniform(-1.0, 1.0, size=(count, 1))
    sin_elev = rng.uniform(0.0, 1.0, size=(count, 1))
    view_up = rng.uniform(-1.0, 1.0, size=(count, 1))
    view_tau = np.cumsum(np.abs(rng.normal(0.0, 0.6, size=(count, 3))) * density[groups], axis=1)
    features = np.concatenate([around, sun, up, down, cos_vs, sin_elev, view_up, view_tau], axis=1)

    around_term = 0.2 + np.exp(-0.5 * around).mean(axis=1)
    f_sun = around_term * (1.0 + 0.6 * cos_vs[:, 0]) * (0.1 + np.exp(-0.4 * sun[:, 5])) * (0.5 + sin_elev[:, 0])
    f_sky = (0.1 + np.exp(-0.6 * up[:, 0]) + 0.5 * np.exp(-0.3 * up[:, 1])) * (0.3 + 0.5 * around_term)
    f_ground = (0.05 + np.exp(-0.5 * down[:, 0]) * np.exp(-0.2 * down[:, 1])) * (1.0 + 0.3 * cos_vs[:, 0])
    sky_share = 1.0 / (1.0 + np.exp(-(0.8 * view_up[:, 0] - 0.3 * view_tau[:, 2] + 0.3 * (f_sky - f_ground))))
    escape = 1.0
    targets = np.stack([f_sun, escape * sky_share, escape * (1.0 - sky_share)], axis=1)
    targets *= np.exp(rng.normal(0.0, 0.08, size=targets.shape))
    return Dataset(features.astype(np.float32), targets.astype(np.float32), groups)


def split_groups(groups: np.ndarray, fraction: float, seed: int) -> tuple[np.ndarray, np.ndarray]:
    unique = np.unique(groups)
    rng = np.random.default_rng(seed + 1)
    rng.shuffle(unique)
    held_count = max(1, int(round(len(unique) * fraction))) if len(unique) > 1 else 0
    is_held = np.isin(groups, unique[:held_count])
    return np.flatnonzero(~is_held), np.flatnonzero(is_held)


def activate(z: np.ndarray, activation: str) -> np.ndarray:
    r = np.maximum(z, 0.0)
    return r * r if activation == "sqrelu" else r


def activation_grad(z: np.ndarray, activation: str) -> np.ndarray:
    r = np.maximum(z, 0.0)
    return 2.0 * r if activation == "sqrelu" else (z > 0.0).astype(z.dtype)


# exp keeps f_sun positive without the dead zone a clamped output has, sigmoid keeps the sky fraction in [0, 1]. the
# shape of the output only parametrises the fit, the loss still compares raw targets
OUTPUT_ACTIVATIONS = ["exp", "sigmoid", "sqrelu"]
EXP_LIMIT = 30.0


def output_activate(z: np.ndarray, kinds: list[str]) -> tuple[np.ndarray, np.ndarray]:
    y = np.empty_like(z)
    dy = np.empty_like(z)
    for o, kind in enumerate(kinds):
        zo = z[:, o]
        if kind == "exp":
            y[:, o] = np.exp(np.minimum(zo, EXP_LIMIT))
            dy[:, o] = np.where(zo < EXP_LIMIT, y[:, o], 0.0)
        elif kind == "sigmoid":
            y[:, o] = 1.0 / (1.0 + np.exp(-zo))
            dy[:, o] = y[:, o] * (1.0 - y[:, o])
        else:
            r = np.maximum(zo, 0.0)
            y[:, o] = r * r
            dy[:, o] = 2.0 * r
    return y, dy


def output_inverse(y: np.ndarray, kinds: list[str]) -> np.ndarray:
    z = []
    for o, kind in enumerate(kinds):
        v = float(y[o])
        z.append(np.log(v) if kind == "exp" else np.log(v / (1.0 - v)) if kind == "sigmoid" else np.sqrt(v))
    return np.array(z, np.float32)


def forward(model: Model, x: np.ndarray) -> tuple[np.ndarray, list[np.ndarray], list[np.ndarray]]:
    pre: list[np.ndarray] = []
    post: list[np.ndarray] = [x]
    a = x
    last = len(model.weights) - 1
    for i, (w, b) in enumerate(zip(model.weights, model.biases)):
        z = a @ w.T + b
        pre.append(z)
        a = output_activate(z, model.outputs)[0] if i == last else activate(z, model.activation)
        post.append(a)
    return a, pre, post


def predict(model: Model, x: np.ndarray) -> np.ndarray:
    return forward(model, x)[0]


def loss_and_grad(y: np.ndarray, t: np.ndarray, weight: np.ndarray) -> tuple[float, np.ndarray]:
    scale = 1.0 / y.size
    d = y - t
    return float(np.sum(d * d * weight) * scale), 2.0 * d * weight * scale


def backward(model: Model, pre: list[np.ndarray], post: list[np.ndarray], dy: np.ndarray):
    gw: list[np.ndarray] = [None] * len(model.weights)  # type: ignore
    gb: list[np.ndarray] = [None] * len(model.weights)  # type: ignore
    last = len(model.weights) - 1
    dz = dy * output_activate(pre[last], model.outputs)[1]
    for i in range(last, -1, -1):
        gw[i] = dz.T @ post[i]
        gb[i] = dz.sum(axis=0)
        if i > 0:
            dz = (dz @ model.weights[i]) * activation_grad(pre[i - 1], model.activation)
    return gw, gb


def init_model(f: int, h: int, t: int, activation: str, outputs: list[str], mean_target: np.ndarray, rng) -> Model:
    sizes = [f, h, h, t]
    weights = [(rng.normal(0.0, 0.5 / np.sqrt(sizes[i]), (sizes[i + 1], sizes[i]))).astype(np.float32) for i in range(3)]
    if activation == "relu":
        weights[0] *= 2.0
        weights[1] *= 2.0
    biases = [np.full(h, 0.1, np.float32), np.full(h, 0.1, np.float32), output_inverse(mean_target, outputs)]
    return Model(weights, biases, activation, outputs)


def train(args, ds: Dataset, train_idx: np.ndarray, held_idx: np.ndarray):
    rng = np.random.default_rng(args.seed)
    x_train, t_train = ds.features[train_idx], ds.targets[train_idx]
    mean = x_train.mean(axis=0, dtype=np.float64)
    std = np.maximum(x_train.std(axis=0, dtype=np.float64), 1e-6)
    norm = lambda x: ((x - mean) / std).astype(np.float32)
    xs_train, xs_held = norm(x_train), norm(ds.features[held_idx])
    t_held = ds.targets[held_idx]
    mean_target = t_train.mean(axis=0, dtype=np.float64)
    weight = (1.0 / np.maximum(t_train.var(axis=0, dtype=np.float64), 1e-12)).astype(np.float32)

    model = init_model(xs_train.shape[1], args.hidden, t_train.shape[1], args.activation, args.outputs, mean_target, rng)
    params = model.weights + model.biases
    m = [np.zeros_like(p) for p in params]
    v = [np.zeros_like(p) for p in params]
    step = 0
    best = (np.inf, None)
    batch = args.batch
    steps_per_epoch = max(1, int(np.ceil(len(xs_train) / batch)))
    total_steps = steps_per_epoch * args.epochs
    check_idx = held_idx if len(held_idx) else train_idx
    xs_check = xs_held if len(held_idx) else xs_train
    t_check = t_held if len(held_idx) else t_train

    for epoch in range(args.epochs):
        order = rng.permutation(len(xs_train))
        for s in range(steps_per_epoch):
            sel = order[s * batch : (s + 1) * batch]
            y, pre, post = forward(model, xs_train[sel])
            _, dy = loss_and_grad(y, t_train[sel], weight)
            gw, gb = backward(model, pre, post, dy.astype(np.float32))
            grads = gw + gb
            norm_sq = sum(float(np.sum(g.astype(np.float64) ** 2)) for g in grads)
            if not np.isfinite(norm_sq):
                continue
            clip = min(1.0, args.clip / (np.sqrt(norm_sq) + 1e-12))
            progress = step / max(1, total_steps - 1)
            lr = 1e-4 + 0.5 * (args.lr - 1e-4) * (1.0 + np.cos(np.pi * progress))
            step += 1
            for i, g in enumerate(grads):
                g = g * clip
                m[i] = 0.9 * m[i] + 0.1 * g
                v[i] = 0.999 * v[i] + 0.001 * g * g
                mh = m[i] / (1.0 - 0.9**step)
                vh = v[i] / (1.0 - 0.999**step)
                params[i] -= (lr * mh / (np.sqrt(vh) + 1e-8)).astype(np.float32)
        held_loss, _ = loss_and_grad(predict(model, xs_check), t_check, weight)
        if np.isfinite(held_loss) and held_loss < best[0]:
            best = (held_loss, [p.copy() for p in params])
        if epoch % max(1, args.epochs // 10) == 0 or epoch == args.epochs - 1:
            print(f"epoch {epoch:4d} held loss {held_loss:.5f} best {best[0]:.5f}", flush=True)

    if best[1] is None:
        raise RuntimeError("training diverged, no finite checkpoint")
    layers = len(model.weights)
    model.weights = best[1][:layers]
    model.biases = best[1][layers:]
    return fold_standardisation(model, mean, std), model, mean, std


def fold_standardisation(model: Model, mean: np.ndarray, std: np.ndarray) -> Model:
    w0 = model.weights[0].astype(np.float64)
    b0 = model.biases[0].astype(np.float64) - w0 @ (mean / std)
    w0 = w0 / std
    weights = [w0.astype(np.float32)] + [w.copy() for w in model.weights[1:]]
    biases = [b0.astype(np.float32)] + [b.copy() for b in model.biases[1:]]
    return Model(weights, biases, model.activation, model.outputs)


def evaluate(pred: np.ndarray, target: np.ndarray) -> list[dict]:
    rows = []
    for o in range(target.shape[1]):
        p, t = pred[:, o].astype(np.float64), target[:, o].astype(np.float64)
        corr = float(np.corrcoef(p, t)[0, 1]) if p.std() > 0 and t.std() > 0 else float("nan")
        ss_res = np.sum((p - t) ** 2)
        ss_tot = np.sum((t - t.mean()) ** 2)
        valid = t > 1e-6 * max(t.mean(), 1e-12)
        ratio = p[valid] / t[valid]
        order = np.argsort(p, kind="stable")
        bins = [(p[b].mean(), t[b].mean()) for b in np.array_split(order, 10) if len(b)]
        rows.append(
            {
                "calib": bins,
                "corr": corr,
                "r2": float(1.0 - ss_res / ss_tot),
                "mean_ratio": float(p.mean() / t.mean()),
                "rel_rmse": float(np.sqrt(np.mean((p - t) ** 2)) / t.mean()),
                "pct": np.percentile(ratio, [5, 25, 50, 75, 95]),
            }
        )
    return rows


def format_report(name: str, rows: list[dict]) -> list[str]:
    lines = []
    for o, r in enumerate(rows):
        label = OUTPUT_NAMES[o] if o < len(OUTPUT_NAMES) else f"out{o}"
        pct = " ".join(f"{p:.3f}" for p in r["pct"])
        lines.append(
            f"{name:8s} {label:9s} corr {r['corr']:.4f} r2 {r['r2']:.4f} mean(pred)/mean(t) {r['mean_ratio']:.4f} "
            f"rel_rmse {r['rel_rmse']:.4f} ratio p5/25/50/75/95 {pct}"
        )
        calib = " ".join(f"{bp:.3f}/{bt:.3f}" for bp, bt in r["calib"])
        lines.append(f"{name:8s} {label:9s} calibration, mean pred/mean target per prediction decile: {calib}")
    return lines


def float_literal(v: float) -> str:
    s = f"{float(v):.9g}"
    if "e" not in s and "." not in s and "inf" not in s and "nan" not in s:
        s += ".0"
    elif "e" in s and "." not in s.split("e")[0]:
        mant, exp = s.split("e")
        s = f"{mant}.0e{exp}"
    return s


def array_block(name: str, values: np.ndarray, size_expr: str) -> list[str]:
    flat = values.reshape(-1)
    lines = [f"public static const f32 {name}[{size_expr}] = {{"]
    for i in range(0, len(flat), 6):
        chunk = ", ".join(float_literal(v) for v in flat[i : i + 6])
        lines.append(f"    {chunk},")
    lines.append("};")
    return lines


def activation_expr(var: str, activation: str) -> str:
    return f"max({var}, 0.0) * max({var}, 0.0)" if activation == "sqrelu" else f"max({var}, 0.0)"


def output_expr(var: str, kind: str) -> str:
    if kind == "exp":
        return f"exp(min({var}, {float_literal(EXP_LIMIT)}))"
    if kind == "sigmoid":
        return f"1.0 / (1.0 + exp(-{var}))"
    return f"max({var}, 0.0) * max({var}, 0.0)"


def export_slang(model: Model, summary: list[str]) -> str:
    h, f = model.weights[0].shape
    t = model.weights[2].shape[0]
    out = ["module cloud_ms_weights;", "", "import common;", "", "// generated by tools/clouds/train_ms.py, do not edit"]
    out += [f"// {line}" for line in summary]
    out += [
        "// weights are row-major [out][in], W[o * in_count + i], applied to raw features",
        f"// outputs: {', '.join(model.outputs)}",
        "",
        f"public static const u32 CLOUD_MS_INPUT_COUNT = {f};",
        f"public static const u32 CLOUD_MS_HIDDEN_COUNT = {h};",
        f"public static const u32 CLOUD_MS_OUTPUT_COUNT = {t};",
        "",
    ]
    sizes = [("H * F", "W0"), ("H", "B0"), ("H * H", "W1"), ("H", "B1"), ("T * H", "W2"), ("T", "B2")]
    arrays = [model.weights[0], model.biases[0], model.weights[1], model.biases[1], model.weights[2], model.biases[2]]
    dims = {"H": h, "F": f, "T": t}
    names = {"H": "CLOUD_MS_HIDDEN_COUNT", "F": "CLOUD_MS_INPUT_COUNT", "T": "CLOUD_MS_OUTPUT_COUNT"}
    for (expr, name), arr in zip(sizes, arrays):
        size = " * ".join(names[d] for d in expr.split(" * "))
        assert arr.size == eval(expr, {}, dims)
        out += array_block(f"CLOUD_MS_{name}", arr, size)
        out.append("")
    ret = f"f32x{t}" if t in (2, 3) else f"f32[{t}]"
    act = lambda v: activation_expr(v, model.activation)
    out += [
        f"public func cloud_ms_eval(f32 features[CLOUD_MS_INPUT_COUNT]) -> {ret} {{",
        "    f32 h0[CLOUD_MS_HIDDEN_COUNT];",
        "    [unroll]",
        "    for (u32 o = 0; o < CLOUD_MS_HIDDEN_COUNT; o++) {",
        "        f32 z = CLOUD_MS_B0[o];",
        "        [unroll]",
        "        for (u32 i = 0; i < CLOUD_MS_INPUT_COUNT; i++) {",
        "            z += CLOUD_MS_W0[o * CLOUD_MS_INPUT_COUNT + i] * features[i];",
        "        }",
        "",
        f"        h0[o] = {act('z')};",
        "    }",
        "",
        "    f32 h1[CLOUD_MS_HIDDEN_COUNT];",
        "    [unroll]",
        "    for (u32 o = 0; o < CLOUD_MS_HIDDEN_COUNT; o++) {",
        "        f32 z = CLOUD_MS_B1[o];",
        "        [unroll]",
        "        for (u32 i = 0; i < CLOUD_MS_HIDDEN_COUNT; i++) {",
        "            z += CLOUD_MS_W1[o * CLOUD_MS_HIDDEN_COUNT + i] * h0[i];",
        "        }",
        "",
        f"        h1[o] = {act('z')};",
        "    }",
        "",
        "    f32 result[CLOUD_MS_OUTPUT_COUNT];",
        "    [unroll]",
        "    for (u32 o = 0; o < CLOUD_MS_OUTPUT_COUNT; o++) {",
        "        f32 z = CLOUD_MS_B2[o];",
        "        [unroll]",
        "        for (u32 i = 0; i < CLOUD_MS_HIDDEN_COUNT; i++) {",
        "            z += CLOUD_MS_W2[o * CLOUD_MS_HIDDEN_COUNT + i] * h1[i];",
        "        }",
        "",
        "        result[o] = z;",
        "    }",
        "",
    ]
    for o, kind in enumerate(model.outputs):
        out.append(f"    result[{o}] = {output_expr(f'result[{o}]', kind)};")
    if t in (2, 3):
        out.append(f"    return f32x{t}(" + ", ".join(f"result[{i}]" for i in range(t)) + ");")
    else:
        out.append("    return result;")
    out += ["}", ""]
    return "\n".join(out)


def parse_array(text: str, name: str) -> np.ndarray:
    body = re.search(rf"{name}\[[^\]]*\]\s*=\s*\{{(.*?)\}};", text, re.S).group(1)
    return np.array([float(s) for s in body.replace("\n", " ").split(",") if s.strip()], dtype=np.float32)


def parse_export(path: Path, activation: str) -> Model:
    text = path.read_text()
    count = lambda n: int(re.search(rf"CLOUD_MS_{n}_COUNT = (\d+);", text).group(1))
    f, h, t = count("INPUT"), count("HIDDEN"), count("OUTPUT")
    weights = [parse_array(text, "CLOUD_MS_W0").reshape(h, f), parse_array(text, "CLOUD_MS_W1").reshape(h, h)]
    weights.append(parse_array(text, "CLOUD_MS_W2").reshape(t, h))
    biases = [parse_array(text, f"CLOUD_MS_B{i}") for i in range(3)]
    outputs = [k.strip() for k in re.search(r"// outputs: (.*)", text).group(1).split(",")]
    return Model(weights, biases, activation, outputs)


def write_test_vectors(path: Path, model: Model, features: np.ndarray) -> None:
    outputs = predict(model, features)
    lines = ["# 8 held-out feature vectors followed by the numpy model outputs", f"count {len(features)}"]
    for i, (x, y) in enumerate(zip(features, outputs)):
        lines.append(f"input {i}: " + " ".join(float_literal(v) for v in x))
        lines.append(f"output {i}: " + " ".join(float_literal(v) for v in y))
    path.write_text("\n".join(lines) + "\n")


def check_slang(path: Path) -> None:
    import shutil
    import subprocess
    import tempfile

    out_count = int(re.search(r"CLOUD_MS_OUTPUT_COUNT = (\d+);", path.read_text()).group(1))
    slangc = shutil.which("slangc")
    if slangc is None:
        print("slangc not on PATH, skipping compile check")
        return
    scratch = Path(tempfile.mkdtemp(prefix="cloud_ms_check_"))
    check = scratch / (path.stem + "_check.slang")
    check.write_text(
        f"import {path.stem};\n\n"
        "RWStructuredBuffer<float> out_buf;\n"
        "StructuredBuffer<float> in_buf;\n\n"
        '[shader("compute")]\n[numthreads(1, 1, 1)]\n'
        "void main() {\n"
        "    float f[CLOUD_MS_INPUT_COUNT];\n"
        "    for (uint i = 0; i < CLOUD_MS_INPUT_COUNT; i++) f[i] = in_buf[i];\n"
        + (f"    float{out_count} r = cloud_ms_eval(f);\n" if out_count in (2, 3) else "    float r[CLOUD_MS_OUTPUT_COUNT] = cloud_ms_eval(f);\n")
        + "    float total = 0.0;\n"
        f"    for (uint o = 0; o < {out_count}; o++) total += r[o];\n"
        "    out_buf[0] = total;\n}\n"
    )
    shaders = Path(__file__).resolve().parents[2] / "Oxylus/src/Render/Shaders"
    cmd = [slangc, str(check), "-I", str(path.resolve().parent), "-I", str(shaders), "-target", "spirv", "-entry", "main",
           "-stage", "compute", "-o", str(scratch / "check.spv")]
    res = subprocess.run(cmd, capture_output=True, text=True)
    print("slangc exit code", res.returncode)
    if res.returncode != 0:
        print(res.stdout + res.stderr)
    shutil.rmtree(scratch, ignore_errors=True)


def main() -> int:
    ap = argparse.ArgumentParser(description="train the cloud multiple scattering network and export it as Slang")
    ap.add_argument("data", nargs="*", type=Path, help="OXMS capture files, concatenated")
    ap.add_argument("--out", type=Path, default=Path(DEFAULT_OUT))
    ap.add_argument("--hidden", type=int, default=16)
    ap.add_argument("--activation", choices=["sqrelu", "relu"], default="sqrelu")
    ap.add_argument("--outputs", default="exp,sigmoid", help="output activations, one per output: exp, sigmoid or sqrelu")
    ap.add_argument("--epochs", type=int, default=300)
    ap.add_argument("--batch", type=int, default=4096)
    ap.add_argument("--lr", type=float, default=3e-3)
    ap.add_argument("--clip", type=float, default=1.0)
    ap.add_argument("--seed", type=int, default=0)
    ap.add_argument("--holdout-fraction", type=float, default=0.1)
    ap.add_argument("--synthetic", type=int, metavar="N", help="generate N synthetic records to the first DATA (or next to --out)")
    ap.add_argument("--test-vectors", type=Path, help="also write 8 held-out inputs and the model's outputs here")
    args = ap.parse_args()

    if args.synthetic:
        data_path = args.data[0] if args.data else args.out.with_suffix(".synthetic.oxms")
        write_dataset(data_path, synthetic_dataset(args.synthetic, args.seed))
        print(f"wrote {args.synthetic} synthetic records to {data_path}")
        args.data = [data_path]
    if not args.data:
        ap.error("data file required unless --synthetic is given")

    ds = to_network_targets(read_datasets(args.data))
    args.outputs = [k.strip() for k in args.outputs.split(",")]
    if len(args.outputs) != ds.targets.shape[1] or any(k not in OUTPUT_ACTIVATIONS for k in args.outputs):
        ap.error(f"--outputs needs {ds.targets.shape[1]} of {', '.join(OUTPUT_ACTIVATIONS)}")
    train_idx, held_idx = split_groups(ds.groups, args.holdout_fraction, args.seed)
    print(f"{len(ds.features)} records, F={ds.features.shape[1]} T={ds.targets.shape[1]}, "
          f"train {len(train_idx)} held-out {len(held_idx)}")

    folded, _, _, _ = train(args, ds, train_idx, held_idx)
    report_idx = held_idx if len(held_idx) else train_idx
    train_rows = evaluate(predict(folded, ds.features[train_idx]), ds.targets[train_idx])
    held_rows = evaluate(predict(folded, ds.features[report_idx]), ds.targets[report_idx])
    report = format_report("train", train_rows) + format_report("held-out", held_rows)
    print("\n".join(report))

    summary = [
        f"data: {', '.join(p.name for p in args.data)}, records: {len(ds.features)}, hidden: {args.hidden}, activation: {args.activation}, outputs: {', '.join(args.outputs)}, "
        f"loss: mse, seed: {args.seed}",
        "held-out correlation: " + ", ".join(
            f"{OUTPUT_NAMES[o] if o < len(OUTPUT_NAMES) else o} {r['corr']:.4f}" for o, r in enumerate(held_rows)
        ),
    ]
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(export_slang(folded, summary))
    print(f"wrote {args.out}")

    rng = np.random.default_rng(args.seed + 2)
    pick = rng.choice(report_idx, size=min(8, len(report_idx)), replace=False)
    if args.test_vectors:
        write_test_vectors(args.test_vectors, folded, ds.features[pick])
        print(f"wrote {args.test_vectors}")

    reread = parse_export(args.out, args.activation)
    diff = float(np.max(np.abs(predict(reread, ds.features[pick]) - predict(folded, ds.features[pick]))))
    print(f"export round trip max abs diff {diff:.3e}")

    check_slang(args.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
