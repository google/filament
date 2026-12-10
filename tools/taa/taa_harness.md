# taa_harness — for agents

Headless, deterministic measurement tool for Filament's TAA. Source: [taa_harness.cpp](taa_harness.cpp)
— its own top-of-file comment covers *how* the tool works (schedule shape, reference
construction, alignment guards); this file covers *how to drive it and read its output*
without re-deriving that from the code.

Use this tool whenever you are changing `filament/src/materials/antiAliasing/taa/taa.mat`,
`TemporalAntiAliasingOptions` (`filament/include/filament/Options.h`), or the TAA resolve path
in `filament/src/PostProcessManager.cpp` / `filament/src/details/Renderer.cpp`, and you need to
know whether the change helped, hurt, or did nothing measurable. Do not judge a TAA change by
eyeballing `gltf_viewer` — that loop is exactly what this tool exists to replace; see the
rationale at the top of `taa_harness.cpp` if you want the full argument.

## Build it

```bash
ninja -C out/cmake-debug taa_harness
```

This alone is sufficient after editing `taa.mat` — it is a source of `libfilament`, and the
dependency chain (material compile → resource package → `taa.cpp` → `libfilament.a` →
`taa_harness`) is wired correctly through ninja. No need for a full `build.sh`.

## Upscaler qualification & GPU performance benchmark (`--benchmark`, `--perf`, `--compare`)

*(For the developer-facing user guide on running the benchmark and interpreting its scores, see
[benchmark.md](benchmark.md).)*

When evaluating or comparing TAA configurations (e.g. Filament's default `taa.mat` vs tuned `-s`
option presets), pass `--benchmark` (`-b`) for quality qualification, `--perf` for isolated GPU
performance timing, or `-b --perf` to run both in a unified 4-axis scorecard.

Instead of running a single model, `--benchmark` executes a curated 11-scenario suite across five
scenes (`Fox.glb`, `BoomBox.glb`, `SubpixelStar.glb`, `SSRReflection.glb`, and
`ArticulatedClockwork.glb`, at `-u 2 -F box` by default) and distills the results into **3 headline
qualification metrics** in decibels (dB, where higher is always better: `+3 dB` = 2x less error
energy, `+6 dB` = 2x lower RMS error) alongside their direct physical units:

1. **`Spatial Quality` (dB & Correlated Detail %)** — Static converged accuracy combining
   silhouette MSE (`0.50`) and whole-frame MSE (`0.50`) on real geometry (`fox_static`,
   `boombox_static`) with phase-correlated Laplacian detail transfer (`detail_transfer_mean`,
   including `star_static`), so neither blur nor ghosting/ringing overshoot (`spurious_hf_mean`)
   can game the score.
2. **`Temporal Stability` (dB & Top-1% / Sub-Pixel Flicker RMS)** — Worst-1% pixel residual
   temporal shimmer (`residual_flicker_top1pct_rms`) and `SubpixelStar` ring flicker
   (`subpixel_ring_flicker_rms`) across static scenes plus a `0.1` render-texel/frame slow camera
   drift (`fox_drift`).
3. **`Motion Robustness` (dB & Dynamic Edge RMSE)** — Combines `edge_rmse_mean` (`0.50`),
   `edge_ghost_peak` (`0.35`), and unrecovered post-motion `edge_tail_error` (`0.15`) across:
   - **Tracked Motion** (`boombox_cam_rotate`, `boombox_cam_dolly`, `fox_obj_translate`,
     `boombox_obj_spin`, and `clockwork_anim` articulated multi-node rigid animation, all with
     `motionVectors = true`)
   - **Unmodeled Motion** (`fox_skinned_run` skeletal animation clip `-A 2`, and `ssr_reflection`
     sliding specular reflection with SSR enabled)
4. **`GPU Performance` (ms, when `--perf` is passed; lower is better)** — Isolated GPU cost of the
   upscaler dispatch in milliseconds (`upscaler_gpu_ms_p50`, `upscaler_gpu_ms_p95`; aggregated in
   `benchmark_summary` as `perf_upscaler_gpu_ms`, `perf_upscaler_gpu_p95_ms`), measured at a
   realistic target viewport (`--perf-resolution 1920x1080` by default) with zero pixel readback
   during the timed window. Differential GPU cost is computed by pairing an identical render-res
   baseline pass (`taa.enabled = false`, `motionVectors = true`, `disable_subpasses = true` so tonemap
   remains an out-of-subpass render pass matching the upscaler's render-pass layout on TBDR GPUs)
   against the upscaled pass (`taa.enabled = true`, `taa.upscaling = u`). Includes CTS anti-cheat
   cross-checks (`timing_discrepancy_ms`, `post_check_passed`, `cts_valid`).

Example side-by-side qualification + GPU performance comparison of Filament's default TAA vs a
custom `-s` preset:

```bash
H=./out/cmake-debug/tools/taa/taa_harness
$H -b --perf -a vulkan --label "Filament TAA" -o /tmp/bench_default.json
$H -b --perf -a vulkan -s adaptive.json --label "TAA (Adaptive)" -o /tmp/bench_adaptive.json
$H --compare /tmp/bench_default.json,/tmp/bench_adaptive.json
```

Pass `-F lanczos` explicitly with `-b` when you want an upscaler-neutral 256-sample true Lanczos-2
reference instead of the fast 32-sample `-F box` default.

### Interactive Browser Result Viewer (`taa_viewer.py`)

When investigating artifacts or comparing two or more configurations visually, pass `-d <dump_dir>`
to `taa_harness` (which automatically writes `<dump_dir>/results.json` and records `"dump_directory"`
in any `-o` JSON) and launch the zero-dependency localhost web viewer:

```bash
H=./out/cmake-debug/tools/taa/taa_harness
$H -b -a vulkan --label "Filament TAA" -d /tmp/dump_taa -o /tmp/bench_taa.json
$H -b -a vulkan -s adaptive.json --label "TAA (Adaptive)" -d /tmp/dump_adaptive -o /tmp/bench_adaptive.json
python3 tools/taa/taa_viewer.py /tmp/bench_taa.json /tmp/bench_adaptive.json
```

`taa_viewer.py` binds strictly to `127.0.0.1` using Python's standard library (`--port 8910`,
`--no-browser`) and provides:
- **Synchronized Multi-Engine Stage**: Lockstep pan, integer pixel-exact zoom (`1x..16x`), and
  crosshairs across `Grid (N-up)`, draggable `Split A|B` curtain, and instant `Flip` (`1..9`, `R`, `B`).
- **Live Compute Heatmaps & Overlays**: Interactive `Thresholded Error Heatmap` (`|Error| > tau`
  over dimmed monochrome scene context, with `Auto Floor` seeded from `msaa_vs_reference_edge_rmse`),
  `Signed Luma Bias (+/-)`, per-pixel `Temporal Flicker (sigma_t)` across the capture window, and
  silhouette `Mask` outline/gating.
- **Metric-Linked Scrubber & Pixel Loupe**: Interactive multi-engine per-frame metric plot marking
  active motion vs static recovery, plus a `16x16` texel loupe and click-to-pin per-frame pixel
  luminance trace.

### Android APK (`:samples:sample-taa-harness`), ADPF Fixed Performance Mode & Systrace Verification

On Android, `taa_harness` is built as a shared library (`libtaa_harness.so`) and packaged alongside
IBL assets and the 5 benchmark glTF models inside the `:samples:sample-taa-harness` APK
(`android/samples/sample-taa-harness`), running via `am instrument -w` on standard `user` builds
with zero private APIs.

```bash
# 1. Build and install libtaa_harness.so into out/android-release/filament
ninja -C out/cmake-android-release-aarch64 taa_harness install

# 2. Assemble the sample-taa-harness APK
cd android && ./gradlew \
    -Pcom.google.android.filament.dist-dir="$PWD/../out/android-release/filament" \
    -Pcom.google.android.filament.tools-dir="$PWD/../out/release/filament" \
    -Pcom.google.android.filament.abis=arm64-v8a \
    :samples:sample-taa-harness:assembleDebug && cd ..

# 3. Run on connected Android device via am instrument -w (or use run_android_benchmark.py)
python3 tools/taa/run_android_benchmark.py --verify-systrace
```

You can also invoke the instrumentation runner directly via `adb`:

```bash
adb install -r -t android/samples/sample-taa-harness/build/outputs/apk/debug/sample-taa-harness-debug.apk
adb shell 'am instrument -w -e fixed_perf "1" -e args "-b -a vulkan" com.google.android.filament.taaharness/.TaaHarnessInstrumentation'
```

You can run both the C++ analytical metric unit test suite (`test_taa_metrics`, which verifies every
spatial, temporal, and motion-curve kernel against closed-form synthetic ground truth) and the
offline Systrace / `--compare` unit test suite on desktop at any time:

```bash
ninja -C out/cmake-debug test_taa_metrics && ./out/cmake-debug/tools/taa/test_taa_metrics
python3 tools/taa/test_verify_systrace.py -v
```

## Before/after workflow for a TAA change

1. `tools/taa/taa_harness_baseline.json` in this directory is a checked-in run against the
   `main`/pre-change state, produced by the command below. Do not regenerate it before your
   change — it is already there.
2. Make your change to the TAA material/options/resolve code.
3. `ninja -C out/cmake-debug taa_harness`
4. Run the **same command** as the baseline (below), redirected to a new file, e.g.
   `-o /tmp/after.json` instead of `-o tools/taa/taa_harness_baseline.json`.
5. Diff the two JSONs' `records` arrays by `(regime, upscaling, metric)`. A few percent of
   movement in `edge_rmse_mean`/`sharpness_mean`/`edge_ghost_peak` is real; treat anything smaller
   than the noise floor (see Gotchas) as noise.
6. If the change is a genuine, intentional improvement (or a deliberately accepted regression),
   regenerate `tools/taa/taa_harness_baseline.json` with the same command and include it in your
   commit, so the baseline always reflects `main`'s current behavior. If you can't explain a
   movement, don't update the baseline — find out what happened first.

The canonical baseline command (also recorded, verbatim, in its own file header fields):

```bash
./out/cmake-debug/tools/taa/taa_harness -e -S 512 -M 4 -F lanczos-filament -q \
    -o tools/taa/taa_harness_baseline.json third_party/models/Fox/Fox.glb
```

Takes about 2.5 minutes on Apple silicon (Metal). For quick iteration while narrowing down a
change, drop to `-F box` (~25s, ~2600 frames vs ~17000) — box is a legitimate reference for
*relative* comparisons (did this run get better or worse than that run), it is just not the
reference to trust for an *absolute* claim about how close TAA is to its target; see Gotchas.

## Running faster: split across processes by hand

The harness is single-process; `-r`/`-u` sweeps run sequentially inside it. Splitting the sweep
across several `taa_harness` invocations and running them in parallel does help, but not by as
much as the process count suggests — measured on the box-filter default sweep (23.0s serial, one
GPU, M3 Max/14 cores):

| processes | split | wall time | speedup |
|---|---|---|---|
| 1 | (serial) | 23.0s | 1.0x |
| 2 | by upscaling | 12.2s | 1.9x |
| 3 | by regime | 11.2s | 2.1x |
| 6 | by (regime, upscaling) | 8.2s | 2.8x |

Gains flatten hard past 2-3 processes: a single shared GPU, not CPU, is the bottleneck once a
couple of processes are hitting it concurrently — the same submission/readback latency this tool
spent a while optimizing away inside one process shows up again as contention across processes.
This is why the harness does not fork internally: the complexity of spawning/managing children
and merging their output isn't worth chasing a ceiling under 3x that's mostly captured at 2-way.

Two-way split, backgrounded and merged:

```bash
./out/cmake-debug/tools/taa/taa_harness -e -u 1 -F box -q -o /tmp/u1.json third_party/models/Fox/Fox.glb &
./out/cmake-debug/tools/taa/taa_harness -e -u 2 -F box -q -o /tmp/u2.json third_party/models/Fox/Fox.glb &
wait
```

Any command-line option that takes a comma-separated list (`-r`, `-u`) can be split this way —
give each process a disjoint subset and run them concurrently. Merge the resulting JSONs (they
share the same header fields; only `records` needs concatenating) with:

```bash
python3 -c '
import json, sys
merged = None
for path in sys.argv[1:]:
    d = json.load(open(path))
    if merged is None:
        merged = d
    else:
        merged["records"] += d["records"]
json.dump(merged, open("/tmp/merged.json", "w"), indent=2)
' /tmp/u1.json /tmp/u2.json
```

## What a run is

One `(regime, upscaling)` pair. `-e` (headless) with no `-r`/`-u` sweeps all 3 regimes ×
{1:1, 2:1} = 6 runs. Regimes:

| regime | what moves | what to expect |
|---|---|---|
| `static` | nothing | ghost-free by construction; measures flicker and steady-state sharpness |
| `camera` | camera (orbit or dolly, see `--camera-motion`) | expected ghost-free; disocclusions should resolve in a handful of frames |
| `object` | `--object-motion animation` (default): the glTF clip; `translate`: the asset's root entity dollies screen-right; `spin`: it rotates about its vertical axis | `animation` on a skinned asset (Fox) deforms the mesh, which per-object motion vectors do not cover, so interior ghosting on it is **expected and not a bug** and `view.motionVectors.enabled` changes nothing. `translate` and `spin` are rigid, i.e. exactly what the motion vectors pass reports: with motion vectors on, interior ghosting should go away and only the dis/occluded silhouette should still have to recover; with them off, the interior smears. |

Motion runs for the first half of the capture window then **stops** — frames past the midpoint
of `--frames` are a static hold, not moving footage. This is deliberate (it turns the second half
into a clean recovery curve); if you're staring at dumped PNGs wondering why the back half looks
frozen, that's why, not a bug.

## Test scenes

`third_party/models/` holds the real-content scenes; `tools/taa/models/` holds synthetic ones added
to isolate a single TAA failure, because a real model mixes several at once and none of them
cleanly.

| scene | what it is for |
|---|---|
| `third_party/models/Fox/Fox.glb` | the default, and what the checked-in baseline is generated from. Thin limbs, hard silhouettes, and the only scene here with a *skinned* animation. **`-A` matters**: 0 (`Survey`, the default) barely moves, 1 is `Walk`, 2 is `Run`. With `--object-motion translate` it is also the rigid moving-object scene with the hardest silhouettes. |
| `third_party/models/BoomBox/BoomBox.glb` | CC0 1.0 specular, metallic/roughness, and normal-mapped content Fox has none of (speaker grilles, brushed metal trim, emissive/chrome controls, and distinct front/back faces). No checked-in baseline — generate one before leaning on it. With `--object-motion spin` it is the moving-object scene whose *interior* has the most to lose to camera-only reprojection: highlights and fine speaker-mesh detail slide across the surface as it turns. |
| `tools/taa/models/ArticulatedClockwork/ArticulatedClockwork.glb` | Apache-2.0 procedural articulated *rigid* multi-node mechanism (8 textured PBR meshes across 9 nodes / 7 animated child nodes in a 3-level hierarchy, zero skins): counter-rotating toothed gears, oscillating pendulum arm with weighted bob, eccentric slider bar, and orbiting satellite block — all moving continuously from `t = 0.0s` so `--object-motion animation` produces strong, measurable per-object motion-vector signal (`clockwork_anim` and `perf_clockwork_anim`). |
| `tools/taa/models/SubpixelStar/SubpixelStar.glb` | sub-pixel flicker on thin high-contrast geometry (below). |
| `tools/taa/models/ParallaxPillar/ParallaxPillar.glb` | a chroma-distinct silhouette edge under camera parallax. |
| `tools/taa/models/SSRReflection/SSRReflection.glb` | chroma motion from a view-dependent reflection on a geometrically static surface. |

Only Fox and ArticulatedClockwork have animation. On every other scene `--object-motion animation` plays
nothing and therefore measures exactly what `static` does — identical numbers, not a second data
point. Don't read them as one. `translate` and `spin` move any scene.

### Measuring motion vectors

`view.motionVectors.enabled` (through `-s`) only changes what TAA does on pixels whose object
*rigidly* moved, so measure it on a rigid `object` run and compare on/off:

```bash
cat > /tmp/mv_on.json <<'EOF'
{ "view": { "motionVectors": { "enabled": true } } }
EOF
H=./out/cmake-debug/tools/taa/taa_harness
$H -e -r object --object-motion spin -F box -q -o /tmp/spin_off.json third_party/models/BoomBox/BoomBox.glb
$H -e -r object --object-motion spin -F box -q -s /tmp/mv_on.json -o /tmp/spin_on.json third_party/models/BoomBox/BoomBox.glb
```

What to look at: `edge_ghost_peak` and `edge_rmse_mean` (the interior and trailing-edge smear
camera-only reprojection leaves behind), `edge_recovery_frames` (whether the dis/occluded strip
still resolves), and `sharpness_mean` (interior detail that misaligned history blurs away). A
`translate` run at the camera dolly's default speed is the same experiment with the roles
swapped; `--camera-motion translate` vs `--object-motion translate` should then agree closely
with motion vectors on, and disagree without them.

With motion vectors off → on, rigid motion cuts `edge_rmse_mean` and `edge_ghost_peak` dramatically
on `BoomBox` (`spin` and `translate`), `Fox` (`translate`), and `ArticulatedClockwork`
(`animation`, where multi-level rigid child transforms translate and counter-rotate across the
frame from `t = 0.0s`). With `motionAdaptiveHistory` on, a moving
object re-arms the global `motionHoldFrames` hold; removing that trigger costs 3-11% of
`edge_rmse_mean` on rigid-motion scenes (the derivation is in
`filament/src/materials/antiAliasing/taa/taa.md`).

### Ring-binned flicker, with `SubpixelStar`

A 256-spoke Siemens star on an unlit backdrop: wedge width falls off linearly toward the centre,
so one static frame holds a continuous sweep from resolved features down to far below a pixel, at
every orientation, and contrast is exactly 1.0 regardless of the harness's IBL and sun. The
generator is checked in beside it — spoke count sets which feature widths land on screen, and
needs retuning for any `-S` other than 512.

The whole-frame `flicker_variance` metric is the wrong tool here, for the reason under
`flicker_variance` below: the failure lives in a few thousand pixels near the centre. When the
model filename is `SubpixelStar.glb`, `taa_harness` automatically computes and emits the four
concentric sub-pixel wedge-width rings natively in the JSON (`subpixel_flicker_0_22px`,
`subpixel_flicker_0_34px`, `subpixel_flicker_0_53px`, `subpixel_flicker_0_80px`, and
`subpixel_ring_flicker_rms`). You can also dump a full jitter cycle and inspect the radial curve
directly:

```bash
./out/cmake-debug/tools/taa/taa_harness -e -r static -u 1 -n 16 -F box -R 8 -q \
    -d /tmp/star/ -o /tmp/star.json tools/taa/models/SubpixelStar/SubpixelStar.glb
```

```python
import numpy as np; from PIL import Image
f = np.stack([np.asarray(Image.open(f"/tmp/star/static_x1/capture_{i:02d}.png").convert("L"))
              for i in range(16)]).astype(np.float32) / 255.
std = f.std(0)
Y, X = np.mgrid[0:512, 0:512]
R = np.hypot(X - 256.0, Y - 275.0)          # star centre at -S 512
for lo, hi in [(14,22), (22,34), (34,52), (52,78)]:
    width = (lo + hi) * 0.5 * 2 * np.pi / (2 * 256)   # wedge width in px at that radius
    print(f"{width:5.2f} px  {std[(R >= lo) & (R < hi)].mean():.4f}")
```

Reference numbers at the time of writing, to tell a regression from the expected shape:

| config | 0.22 px | 0.34 px | 0.53 px | 0.80 px |
|---|---|---|---|---|
| `boxClipping: NONE` | 0.0364 | 0.0357 | 0.0305 | 0.0232 |
| defaults | 0.0595 | 0.0602 | 0.0746 | 0.0235 |
| `motionAdaptiveHistory: true` | 0.0131 | 0.0135 | 0.0121 | 0.0078 |

Two things that shape are meant to show. The history box makes flicker **worse** than no clipping
at all, but only below about 0.7 px — at 0.80 px and above `defaults` and `NONE` agree to four
decimals, so anything that moves those columns is not this effect. And `motionAdaptiveHistory` is
what fixes it, landing below `NONE`, which is the case it exists for: a change that looks fine on
Fox and quietly puts the third column back up near `defaults` has broken it.

## Metric glossary (with the gotcha that goes with each)

- **`edge_rmse_mean`** / **`edge_rmse_frame_N`** — error against the reference, masked to
  silhouette texels. **Gotcha:** frame 0 (pre-motion, fully converged) is *not* zero. That's the
  floor contributed by the reference definition itself (reconstruction-kernel mismatch, 8-bit
  quantization) — read `edge_ghost_peak` for the part actually caused by motion.
- **`edge_ghost_peak`** — worst captured frame's edge error, **with the frame-0 floor already
  subtracted out**. This is "how bad did it get," isolated from reference-definition noise.
- **`edge_tail_error`** — residual edge error above the frame-0 floor on the final captured frame
  (half a capture window after motion stopped); isolates unrecovered stale-history lock.
- **`edge_end_rmse`** — silhouette RMSE on the final captured frame after motion stops.
- **`detail_transfer_mean`** / **`edge_detail_transfer_mean`** — phase-correlated Laplacian
  projection $\langle \nabla^2 I, \nabla^2 R \rangle / \|\nabla^2 R\|^2$. Unlike `sharpness_mean`,
  only high-frequency detail that is *in phase* with the reference counts positively (`1.0` =
  matches reference detail); ghost double-edges and out-of-phase ringing cannot inflate it.
- **`spurious_hf_mean`** — orthogonal / overshoot Laplacian residual relative to the reference,
  isolating high-frequency ringing, aliasing, and ghost-edge energy.
- **`flicker_top1pct_rms`** / **`residual_flicker_top1pct_rms`** — RMS temporal standard deviation
  over the worst 1% of pixels (without / with per-frame ground truth subtracted), avoiding the
  whole-frame background dilution of `flicker_variance` and isolating shimmer even during slow
  camera drift (`0.1` tx/frame).
- **`subpixel_flicker_0_22px`** .. **`0_80px`** / **`subpixel_ring_flicker_rms`** — emitted
  automatically on static `SubpixelStar.glb` runs for feature widths of `0.22`, `0.34`, `0.53`, and
  `0.80` output pixels.
- **`edge_recovery_frames`** — frames after motion stops until edge error returns to within 25%
  of the peak-minus-floor transient. **`-1` means it never recovered within the capture window** —
  that's a real finding, not a missing value; don't filter it out as `NaN`.
- **`sharpness_mean`** / **`sharpness_frame_N`** — high-frequency energy vs the reference, as a
  ratio. **Gotcha: a large relative change here can be an invisible absolute change.** It is a
  ratio of high-frequency *energy*, and that is a small fraction of a typical image, so a big
  move in it is a sub-LSB move nearly everywhere. Measured: a change that took `sharpness_mean`
  from 1.10 to 1.40 -- 27% -- altered the image by a mean of 0.35/255, with 0.4% of pixels
  differing by more than 8/255. Never conclude a sharpness change is worth shipping from this
  number alone; dump frames with `-d` and take a per-pixel delta. **Gotcha: 1.0 is not "perfect."** It means "matches whatever kernel `--reference-filter`
  integrated against." With the default `lanczos-filament` (the actual polynomial `taa.mat`
  evaluates, not an idealized Lanczos-2), 1.0 would mean TAA hits what it's targeting exactly;
  the current baseline sits close to that target in every regime (roughly 0.97–1.14 -- see the
  next gotcha for why it can land above 1.0), which says TAA closely matches its own polynomial's
  intent, not that it matches an idealized Lanczos-2 -- run `-F lanczos` to check that instead,
  where the baseline currently sits a bit lower (roughly 0.86–1.01). Never compare a `sharpness_mean`
  computed under one `--reference-filter` to one computed under another — they're different
  kernels, not just different precision.
- **`edge_sharpness_mean`** / **`edge_sharpness_frame_N`** — the same high-frequency-energy ratio
  as `sharpness_mean`, restricted to the silhouette mask. Whole-frame sharpness is a poor stand-in
  for this: silhouettes are typically only a few percent of the frame (see `edge_fraction`), so
  `sharpness_mean` is almost entirely driven by non-edge content and can't tell you whether edges
  specifically are soft under motion. **Gotcha: normalized differently from `sharpness_mean`.**
  Whole-frame sharpness divides by a single, fixed frame-0 reference energy for every frame in the
  series; this metric divides frame k's edge-masked energy by frame k's *own* reference's
  edge-masked energy, because the mask is a union across the whole motion sweep (see
  `edge_recovery_frames`'s note on the mask) -- most of that union is background or object-interior
  at any single frame, so frame 0's edge content there is a poor stand-in for what the silhouette
  actually looks like once the sweep reaches it. `edge_rmse_frame_N` already makes this same choice
  for the same reason. Don't compare `edge_sharpness_mean` numerically against `sharpness_mean` as
  if they were on the same scale -- they usually land close (both are ~1.0-centered ratios against
  a converged reference) but for different reasons, and treating a gap between them as meaningful
  on its own, without checking whether it holds up per-frame, invites reading noise as signal.
- **`flicker_variance`** / **`edge_flicker_variance`** — temporal variance across the capture
  window on `static`. Only meaningful over a full jitter cycle (default 16 frames = one
  `HALTON_23_X16` cycle); a shorter `--frames` measures jitter phase, not stability.
  **Gotcha: both are whole-frame means, and flicker is almost never whole-frame.** It
  concentrates wherever the content is hardest -- sub-pixel geometry, a silhouette, a specular
  highlight -- which is usually a small percentage of the pixels, so a change that triples the
  flicker where it lives can move these numbers by a third and read as ordinary noise. A change
  aimed at flicker needs a metric masked to the region it targets (see "Test scenes" for the
  ring-binned version) before either an improvement or a regression can be believed.
- **`reference_alignment_x/y/gain`** — self-check, not a TAA metric. `gain` is the fraction of
  error a sub-texel realignment would remove; near-zero means the reference is correctly centred.
  **If the harness prints a `WARNING` about this, every other number in that run is unreliable**
  — stop and fix the reference construction (or increase `--reference-samples`/`--warmup`)
  before trusting anything else in the file.
- **`msaa_*`** (only present with `--msaa N`) — cross-check against an independently rendered
  hardware-MSAA reference, sharing none of the harness's own jitter math. `msaa_vs_reference_edge_rmse`
  is the **noise floor**: two legitimate references disagreeing with each other. A TAA error
  below this number is not distinguishable from measurement noise; only trust conclusions drawn
  from errors clearly above it. In the checked-in baseline this floor is ~0.02-0.026 depending on
  regime; 1:1 TAA-vs-reference error sits below it in every regime, 2:1 sits clearly above it in
  every regime.
- **`aliased_*`** (only meaningful for `--camera-motion rotate --jitter-pattern helix4` at 2:1) —
  exactness check against a plain non-antialiased render at output resolution. Only interpretable
  in that specific configuration; ignore it otherwise.
- **`upscaler_gpu_ms_p50`** / **`upscaler_gpu_ms_p95`** (with `--perf`; aggregated in
  `benchmark_summary` and `benchmark` records as **`perf_upscaler_gpu_ms`** /
  **`perf_upscaler_gpu_p95_ms`**) — differential GPU cost of the upscaler in milliseconds
  (`frame_gpu_ms_p50 - baseline_gpu_ms_p50` for p50, `frame_gpu_ms_p95 - baseline_gpu_ms_p50`
  for p95). Lower is better.
- **`frame_gpu_ms_p50`** / **`baseline_gpu_ms_p50`** / **`frame_gpu_ms_iqr`** (with `--perf`;
  aggregated as `perf_frame_gpu_ms`, `perf_baseline_gpu_ms`, `perf_frame_gpu_iqr_ms`) —
  median full-frame GPU time with upscaler enabled, median render-resolution baseline GPU time, and
  interquartile range (`p75 - p25`, noise/stability indicator).
- **`timing_discrepancy_ms`** / **`post_check_passed`** / **`cts_valid`** (with `--perf`;
  aggregated as `perf_timing_discrepancy_ms`, `perf_post_check_passed`, `perf_cts_valid` /
  `cts_valid`) — CTS anti-cheat metrics: `timing_discrepancy_ms` is the largest of three flushed
  N-frame window checks comparing per-frame hardware GPU **means** against per-frame window
  wall-clock **means** (under-reported upscaler mean vs incremental wall-clock mean, over-reported
  baseline mean, and over-reported frame mean); validity requires `perf_frame_gpu_ms > 0` and
  `perf_timing_discrepancy_ms <= max(0.5 ms, 25% of mean frame GPU time)` (where `perf_frame_gpu_ms`
  remains the mean across scenarios of median frame GPU time).
  `post_check_passed` (`1.0` = pass) captures the upscaled output on drain frame 0 and a
  native-resolution aliased render at the identical final pose on drain frame 1, verifying exact
  output dimensions, all finite RGB pixels, mean luma `> 1e-4`, and `RMSE < 0.25` against the
  aliased native render. `cts_valid` combines these with Android ADPF Fixed Performance Mode
  (required on Android) and thermal stability, requiring the worst (maximum) thermal status
  observed across startup and the start/end of every timed window (recorded in
  `thermal_status_end`) to be `<= LIGHT` (`<= 1`).

## CLI cheat sheet (defaults as of this file; `--help` is authoritative)

| flag | default | for |
|---|---|---|
| `-b`, `--benchmark` | off | run the 11-scenario upscaler qualification benchmark and print the scorecard |
| `--perf` | off | run the GPU performance benchmark (paired differential timing, zero readback in timed window); combine with `-b` for a 4-axis scorecard |
| `--perf-resolution <WxH>` | `1920x1080` | output viewport resolution for `--perf` runs (`render = W/u x H/u`) |
| `--perf-warmup <N>` | `64` | untimed warmup frames per `--perf` run |
| `--perf-frames <N>` | `128` | timed frames per `--perf` run |
| `--label <name>` | auto | display name for this configuration in benchmark scorecards and `--compare` |
| `--compare <a.json,b.json,...>` | off | print a side-by-side comparison table of benchmark JSON files (runs standalone without GPU) |
| `--ssr` | off | enable screen-space reflections (automatically enabled on `ssr_reflection` in `--benchmark`) |
| `-r static,camera,object` | all three | which regimes to run (single-model mode) |
| `-u 1,2` | `2` (`-b`) / `1,2` | upscaling factors |
| `-S` | 512 | output resolution (square) |
| `-F box\|lanczos\|lanczos-filament` | `box` (`-b`) / `lanczos` | reference reconstruction kernel — see Gotchas above |
| `-M` | 0 (off) | MSAA cross-check sample count; capped at 4 by the CLI (8x silently renders identically to 4x on hardware without 8x support, e.g. Apple silicon, so the flag doesn't offer it) |
| `-W` | 64 | warmup frames before motion; measured-converged, don't lower casually |
| `-n` | 16 | capture frames (should stay a full jitter cycle for flicker metrics) |
| `-R` | 0 (auto: 32 for `box`, 256 for either Lanczos variant) | reference accumulation samples |
| `--camera-motion rotate\|translate` | `rotate` | orbit vs pure dolly (parallax only, no rotation) |
| `--camera-speed` | 90 (deg/s) | rotate-mode angular speed |
| `--camera-texels-per-frame` | 3.5 | translate-mode parallax speed, in render-resolution texels/frame at the target's depth |
| `--camera-translation-align as-requested\|pixel\|subpixel` | `as-requested` | isolates history-buffer resampling specifically — `pixel` = every reprojection an exact texel fetch, `subpixel` = every reprojection a half-texel fetch. Also applies to `--object-motion translate` |
| `--object-motion animation\|translate\|spin` | `animation` | what the `object` regime moves: the glTF clip, the asset's root entity dollying screen-right, or the root entity spinning about its vertical axis. Only the last two are rigid, i.e. visible to motion vectors |
| `-A` | 0 | which glTF animation `--object-motion animation` plays — **check this**, the default is often not the one that moves; see Test scenes |
| `--animation-start` | 0.0 | start offset in seconds within the glTF animation clip (e.g. to skip stationary intro frames on clips that do not start in motion) |
| `--object-speed` | 0 (= mode default: 1.0 / 90) | `animation`: playback multiplier; `spin`: degrees/second |
| `--object-texels-per-frame` | 3.5 | `translate` speed, in render-resolution texels/frame at the target's depth — same convention and default as `--camera-texels-per-frame` |
| `-d <dir>` | off | dump captures/references/amplified diffs/mask as PNGs — use this to actually *look at* a discrepancy the numbers flag |
| `--dev` | off | capture lossless per-frame TAA inputs (`color`, `depth`, `mv`), pre-tonemap HDR output (`output_hdr`), quick-look PNG previews, and `dev_frames.json` dispatch metadata into `<dump_dir>/<scenario>/dev/` (auto-defaults `-d` to `<output>.dev` if omitted) |
| `--dev-all-frames` | off | with `--dev`, capture every warmup frame (`0..W-1`) in addition to the default final warmup frame (`W-1`) + capture window (`0..K-1`), enabling cold-start offline replay |
| `--benchmark-filter <csv>` | all | case-insensitive substring filter for `--benchmark` scenarios (e.g. `fox_obj_translate,boombox_obj_spin`) |
| `-s <settings.json>` | off | full `TemporalAntiAliasingOptions` and `MotionVectorsOptions` via the same JSON `gltf_viewer`'s viewer reads/writes (TAA `enabled`/`upscaling` are schedule-owned and ignored) |
| `-q` | auto | suppress the progress bar (auto-on already when stderr isn't a terminal) |
| `--visualize-disocclusion` | off | replace every frame with `taa.mat`'s disocclusion rejection mask (white = history fully rejected) -- pair with `-d`, and ignore that run's metrics |

## JSON output shape

```json
{
  "model": "...", "backend": "3",   // 3 = Metal; see backend::Backend in DriverEnums.h
  "size": 512, "width": 512, "height": 512, "warmup_frames": 64, "capture_frames": 16,
  "reference_filter": "lanczos-filament", "reference_samples": 256, "msaa": 4,
  "camera_motion": "rotate", "camera_speed_deg_per_sec": 90,
  "object_motion": "animation", "animation": 0, "object_speed": 1,   // or object_texels_per_frame / object_speed_deg_per_sec
  "records": [
    { "regime": "static", "upscaling": 1, "metric": "edge_rmse_mean", "value": 0.0212 },
    ...
  ]
}
```

Flat `(regime, upscaling, metric) -> value` rows — trivial to load and filter with any JSON
library; no nested schema to navigate. `--compare` verifies that compared JSON files share
compatible parameters (reference filter, resolution, warmup/capture frame counts, reference sample
count, perf resolution/frame counts, and matching upscaling factors), exiting with status `1` if
they disagree.

## Things that look like bugs and aren't

- Sharpness above 1.0 (seen in most regimes of the current baseline under the default
  `lanczos-filament` reference, e.g. static 1:1 sits at 1.07) — TAA's reconstruction filter can
  legitimately be sharper than the reference kernel; it is a ratio, not a bounded score, and
  above 1.0 is not an error.
- `edge_recovery_frames: -1` — did not recover within the window, a real (bad) result.
- Back half of a `--dump` capture sequence looking frozen — motion stops at the midpoint by
  design (see "What a run is" above).
- `box` and `lanczos` giving noticeably different `sharpness_mean` than `lanczos-filament` for
  the same run (static 1:1 in the current baseline: 0.87 / 0.95 / 1.07 respectively) — expected;
  see the `-F` gotcha above. The gap between the two Lanczos variants (idealized vs the polynomial
  `taa.mat` actually evaluates) narrowed considerably when that polynomial was refit for accuracy
  (see `lanczos2_SquaredInputApproximate`'s comment) but is still there and still the dominant
  term over the box/idealized-Lanczos gap. Re-derive the exact split before citing a number; it
  moves as the harness's own defaults (warmup, motion speed, etc.) are tuned.

## Dev Mode (`--dev`) & Pipeline Inspector

When a benchmark scenario scores poorly or a TAA artifact needs root-cause investigation, `--dev`
captures every lossless GPU input and pre-tonemap output of the TAA pass alongside exact per-frame
dispatch metadata — without perturbing image usage flags, layout transitions, or numerical outputs.

### How to run

```bash
# Isolated benchmark scenario with full dev bundle:
./out/cmake-debug/tools/taa/taa_harness -b --benchmark-filter fox_obj_translate \
    --dev -d /tmp/dev_fox -o /tmp/dev_fox.json

# Cold-start capture (every warmup frame 0..W-1 + every capture frame 0..K-1 for offline replay):
./out/cmake-debug/tools/taa/taa_harness -b --benchmark-filter fox_obj_translate \
    --dev --dev-all-frames -d /tmp/dev_fox_all -o /tmp/dev_fox_all.json

# On Android via run_android_benchmark.py (automatically pulls dev/ bundles back to host):
python3 tools/taa/run_android_benchmark.py --benchmark-filter fox_obj_translate --dev

# Open in the localhost interactive Pipeline Inspector:
python3 tools/taa/taa_viewer.py /tmp/dev_fox
```

### Zero-perturbation capture architecture

Filament exposes an internal capture hook via `DebugRegistry::setTaaDebugCapture()` and
`DebugRegistry::getDataSource("d.taa.last_frame_metadata")` (active in both Debug and Release builds
on Desktop and Android). When armed, `PostProcessManager::taa()` attaches lightweight `SAMPLEABLE`-only
shader copy passes (`taaDebugCopy.mat`) into caller-owned staging textures. Because every tapped
FrameGraph texture already carries `SAMPLEABLE`, this adds zero `BLIT_SRC`/`TRANSFER_SRC_BIT` usage
flags and preserves identical render-pass behavior and numerical outputs.

### On-disk bundle layout (`<dump_dir>/<scenario>/dev/`)

By default `--dev` captures the final warmup frame (`warmup_{W-1}`, enabling frame-0 `k-1 -> 0` warp
verification) plus every capture frame (`capture_00..capture_{K-1}`). Add `--dev-all-frames` to also
capture `warmup_00..warmup_{W-2}`.

Every captured frame writes **lossless NumPy `.npy` tensors** at full uncropped texture extent
(preserving GuardBand margins, **top-left row origin**) plus **quick-look 8-bit `.png` previews**
alongside `dev_frames.json`:

| Buffer | `.npy` dtype & shape | Contents |
|---|---|---|
| `color` | `<f2`, `(srcH, srcW, 4)` | Jittered linear HDR input color (`RGBA16F`) |
| `depth` | `<f4`, `(srcH, srcW)` | Reversed-Z `[1, 0]` clip-space depth (`R32F`) |
| `mv` | `<f2`, `(srcH, srcW, 2)` | Per-object motion vectors fed to TAA (when active) |
| `output_hdr` | `<f2`, `(outH, outW, 4)` | Pre-tonemap linear HDR TAA output (`RGBA16F`) |

`dev_frames.json` records `"origin": "top-left"`, `"capture_png_origin": "bottom-left"`, a
copy-pasteable single-scenario `"repro_command"`, and for each frame: `dispatch` (`sequence_index`,
`source_texture_size`, `output_texture_size`, `source_viewport`, `target_viewport`,
`vk_source_view_offset`, `vk_target_view_offset`, `jitter`, `previous_jitter`, `motion_vector_scale`,
`motion_vector_offset`, `upscaling`, `sharpness`, `feedback`, `variance_gamma`, `motion_hold_amount`,
`ev100`, `raw_exposure`, formats, flags), `camera` pose, column-major 4x4 `matrices` (`projection`,
`vulkan_projection`, `view`, `reprojection`), and per-buffer `stats` (`min`, `max`, `mean`,
`nan_count`, `inf_count`).

Offline Python scripting requires only NumPy:

```python
import json, numpy as np
meta = json.load(open("/tmp/dev_fox/fox_obj_translate_x2/dev/dev_frames.json"))
f1 = next(f for f in meta["frames"] if f["key"] == "capture_01")
color = np.load("/tmp/dev_fox/fox_obj_translate_x2/dev/" + f1["files"]["color"]["npy"])
depth = np.load("/tmp/dev_fox/fox_obj_translate_x2/dev/" + f1["files"]["depth"]["npy"])
mv    = np.load("/tmp/dev_fox/fox_obj_translate_x2/dev/" + f1["files"]["mv"]["npy"])
mv_px = mv * np.array(f1["dispatch"]["motion_vector_scale"])  # source-texel delta cur -> prev
```

### Interactive Web Viewer Dev Inspector (`taa_viewer.py`)

When opening a dump directory containing `dev/dev_frames.json`, `taa_viewer.py` unlocks:

- **Pipeline 6-tile Grid (`P`)**: synchronized view of `Input HDR | Depth | Motion Vectors | Pre-Tonemap HDR Out | Rendered Capture | Error Heatmap (or Warp Residual / Signed Bias / Reference)` with lockstep zoom, pan, and crosshair.
- **Live Client-Side `.npy` Controls**: HDR Exposure (`-6..+6 EV`), Reinhard/sRGB/Linear curve, magenta `NaN/Inf` highlighting; Reversed-Z Depth (`Auto P2-P98`, `Log View-Z`, `Raw`); Optical-Flow MV HSV color wheel + zoom-adaptive `Quiver` arrows; and `Padding` (`V`) toggle switching between active viewport crop and full uncropped GuardBand texture with dashed cyan viewport border.
- **Live `Warp(k-1) -> k` Sanity Checks**: warp previous frame's `color` into frame `k` using either MVs or `vulkan_projection * view` + `depth` (including `warmup_{W-1} -> capture_00`) and inspect `Warp Residual |Warp(k-1) - k|` to immediately isolate jitter, matrix, guardband, or MV sign/scale bugs.
- **Warmup Timeline (`W`)**: include captured warmup frames on the frame scrubber and chart.
- **Supercharged `16x16` Loupe & Dispatch Metadata Tab**: exact float16/float32 readouts at the hovered/pinned pixel, cyan MV and amber Camera+Depth reprojection arrows drawn on the viewport and loupe, frame-to-frame (`k-1 -> k`) metadata delta highlighting, and a one-click **Copy Repro** button.

## Debugging `depthDisocclusion` specifically

`--visualize-disocclusion` replaces every rendered frame with the mask `taa.mat` computes
(white = history fully rejected, black = trusted), so a `-d` dump shows exactly which texels the
test fires on. Use it with a short capture and a throwaway reference -- the metrics from such a
run describe the mask, not the image, and are meaningless:

```bash
echo '{ "view": { "taa": { "depthDisocclusion": true } } }' > /tmp/dd_on.json
./out/cmake-debug/tools/taa/taa_harness -e -r static -u 1 -F box -R 1 -n 8 -q \
    --visualize-disocclusion -d /tmp/mask/ -s /tmp/dd_on.json \
    -o /tmp/ignore.json third_party/models/Fox/Fox.glb
```

Then count firing texels per frame out of `capture_NN.png`. This is the difference between "fires
on a handful of silhouette texels" and "fires over the whole image" -- two failures that look
identical in the aggregate numbers, and the reason a static-scene regression that cost
`edge_flicker_variance` +292% was chased for a while as a whole-image effect when it was ~130
texels out of 262144.

**Nothing here covers a slowly-moving camera, and that is a real gap.** `static` holds the camera
matrix bit-identical, so its reprojection delta is exactly zero; the `camera` regimes run at 3.5
(`translate`) and ~17 (`rotate`) render texels/frame. There is nothing in between, so anything
whose behaviour depends on the delta being *small* rather than *zero* measures clean in every
regime the sweep runs. That is not a hypothetical: it hid a bug where a tenth of a texel per frame
rejected history on every edge in the frame. A slow pan, the ease at either end of a camera move,
and the coast after a `FreeFlightManipulator` key release all live in that gap. Add a barely-moving
run by hand:

```bash
./out/cmake-debug/tools/taa/taa_harness -e -r camera -u 1 -F box -R 1 -n 8 -q \
    --camera-motion translate --camera-texels-per-frame 0.1 \
    --visualize-disocclusion -d /tmp/drift/ -s /tmp/dd_on.json \
    -o /tmp/ignore.json third_party/models/Fox/Fox.glb
```

A tenth of a render texel per frame is visually static but numerically moving. The mask should
stay near-empty there too; it once went to ~150 texels a frame.

The expectation the current code is written to: on a static scene the mask must be **empty**
(0-2 texels a frame is the measured floor), at 1:1 and under upscaling alike. Any more than that
is a bug in the jitter tolerance, not a tuning question -- see the depth-spread derivation in
`taa.mat`'s `depthDisocclusion` block.

## When to reach for the simulator instead

[taa_sim.py](taa_sim.py) is a 1-D model of the accumulation arithmetic alone -- no GPU, no
polynomial kernel, no YCoCg, no ray-clip, one dimension. It answers a different question from
this harness: not "did this change help on real content" but "what is this term actually doing".

Reach for it when a difference is *systematic* rather than content-dependent -- anything about
the kernel, the clamps, the jitter sequence, or how upscaling changes the accumulation. It
computes an effective MTF by driving a cosine to convergence and projecting the result back,
which separates bias from variance in a way no measurement on real content can: this harness's
metrics mix the two, and on real content the variance term usually dominates.

That distinction resolved the upscaled-sharpness question. Every measurement here pointed at the
deringing clamp; the simulation showed deringing costs a few percent and the *history box* costs
an order of magnitude, which then reproduced on `SubpixelStar` at 2:1 once the right scene was
used. The harness could not have shown it, because the effect lives above 0.2 cycles/pixel and
`DamagedHelmet` has almost no energy there -- box clipping off changes it by 0.20/255 against
`SubpixelStar`'s 2.04/255.

The converse also holds: the simulator cannot tell you whether anything is *visible*. Pair it
with a per-pixel delta from a `-d` dump before believing a change matters, and see the
`sharpness_mean` gotcha below.

## What this tool does not measure yet

No disocclusion-mask-specific *metrics* -- `--visualize-disocclusion` renders the mask so it can
be dumped and looked at (see "Debugging `depthDisocclusion` specifically" above), but nothing
aggregates it into the JSON, so "how many texels fired" still has to be counted out of the dumped
PNGs by hand.

The silhouette mask is a luminance-gradient heuristic on the reference image, not a true
depth-edge mask. One backend per run — nothing here is cross-backend validated. Every scene under
"Test scenes" has been exercised through the tool, but only the checked-in baseline (`Fox.glb`,
default settings) is regression-tested; the others are run ad hoc, so a number quoted from one of
them is a snapshot rather than something being held. Don't extrapolate beyond what was actually
run.
