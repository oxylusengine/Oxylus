# Cloud multiple scattering trainer

`train_ms.py` fits a small MLP (F -> H -> H -> 2) to Monte Carlo multiple scattering captures and exports it as a Slang module. Needs numpy only.

```
python3 tools/clouds/train_ms.py capture.oxms
python3 tools/clouds/train_ms.py a.oxms b.oxms
python3 tools/clouds/train_ms.py capture.oxms --hidden 32 --activation relu --epochs 500 --seed 3 --out some/path.slang
python3 tools/clouds/train_ms.py --synthetic 200000 --out /tmp/w/cloud_ms_weights.slang
```

Default output is `Oxylus/src/Render/Shaders/cloud_ms_weights.slang`. `--test-vectors PATH` also writes 8 held-out feature vectors and the model's outputs for verifying the shader. Several capture files are concatenated and must share F and T. `--synthetic N` writes N fake records to the first data path, or next to `--out` and trains on them (self test). If `slangc` is on PATH the export is compiled as a check.

## Capture format

Little-endian binary:

- header: magic `OXMS` (4 bytes), then u32 version (1), u32 feature_count F, u32 target_count T, u32 record_count N
- N records of (F + T + 1) float32: F features, T targets, then `group_id`

Features must already be transformed on the GPU (log1p optical depths, cosines). The trainer reads F from the header and standardises internally, folding the standardisation into the first layer so the shader evaluates raw features. `group_id` is an integer-valued id of the scene, preset or seed that produced the sample. About 10% of distinct groups are held out so validation measures generalisation to unseen clouds.

## Model

The captures hold three targets (sun, sky, ground), the network has two outputs: `f_sun` (target 0, raw) and `f_sky`, the sky fraction `sky / (sky + ground)`. The shader scales the sky and ground radiance by that fraction, so the split is exact under a uniform environment. Records with `sky + ground <= 0` are dropped.

Hidden activation is squared ReLU (`max(x, 0)^2`, or `relu` with `--activation relu`). Outputs default to `exp` for f_sun and `sigmoid` for the sky fraction (`--outputs`, also `sqrelu`). A clamped output went dead on the dimmest decile of f_sun. The activation only shapes the model, the loss still compares raw targets.

The loss is plain squared error on raw targets, each output divided by the constant `var(t_o)` from the training split. Targets are noisy Monte Carlo estimates, so any loss that reweights or transforms by the per-sample target (relative error, log) biases the fit and loses energy. Constant normalisation keeps the fit unbiased under zero-mean noise. Check that held-out `mean(pred)/mean(target)` is about 1.0 per output. The report also prints a calibration line per output, mean prediction against mean target in each decile of the prediction.
