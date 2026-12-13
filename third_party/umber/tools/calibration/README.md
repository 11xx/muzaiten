# Frame timing controls

Run from the repository root with a fresh output directory. Use a quiet device and keep
its normal power policy. The runner requires Linux, a C11 compiler, GNU-compatible linker
wrapping, Bash, Python 3, flock and the regular Umber Vulkan build dependencies. Pick the
ICD explicitly with VK_DRIVER_FILES when multiple devices are present.

```sh
python3 -IB tools/calibration/test.py
tools/calibration/run.sh "$HOME/.cache/umber-frames" gpu
```

The `cpu` selector requires a Vulkan CPU device. Both profiles must support timestamps.
The output includes frame observations, provenance, a summary, and separate Autopsy
run and comparison outputs. The reporter checks device and driver names across all three profiles. Select a
single ICD and check the physical device when adapters have identical names. A clock marked unavailable
cannot support a frequency-normalized claim.

## Interpreting an observation

The test scene is a fixed 960 by 540 offscreen frame with 30 text runs and one fill.
Each comparison alternates order across four rounds. Each arm records the first draw
of its block, eight warmups and 48 steady frames. The first draw of the process can
include pipeline setup. Later block starts share process and device caches. All samples
remain in `frames.tsv`. Summary percentiles use nearest ranks on the steady population.
Four within-round differences of medians are reported alongside their median.

The ordinary arm has no diagnostic flags. Its control draws the same frame. The
positive control adds at least 200 microseconds of measured host work after scene
construction. The work interval includes construction, that work, the draw call and
synchronized completion. GPU execution can overlap CPU work. Do not add GPU time to
the work interval or infer a driver wait by subtraction. The injected delay checks
the measurement boundary. It is not an estimate of physical GPU throughput.

The two instrumented arms request detailed diagnostics or the standard Autopsy
attribution mask. Both bypass whole-plan replay. The linker counts replay and text
placement separately because a retained row can skip placement on a freshly built
plan. The ordinary arm must replay after warmup. Discard an invalid run as a unit.
Preserve genuine long frames. The delay check compares the measured change with
the identical-arm noise and the time spent injecting the delay. A noisy control
makes the run inconclusive. Never certify tiny differences from this check alone.

The actual Autopsy CLI separately profiles the captured scene, then compares Vulkan
1.3 and 1.1 paths. Check the report metadata and four full samples per profile.
These runs have their own recording policy, scheduling and warmup. The first
full and floor passes include viewport accounting. Keep the reports separate from
ordinary-path observations.

## Batched GPU dispatches

Optionally pass a tab-separated file with integer columns `count`, `block`, `index`,
`gpu_ns` and the number of leading blocks to exclude per count. Blocks and indices
are zero based and contiguous. Every block must have equal width. The summary keeps
index zero separate from subsequent dispatches. Each distribution includes the
greatest common divisor of its observed nanoseconds. A coarse repeated grid can hide
small changes. This observation does not establish the hardware clock period.

```sh
python3 -IB tools/calibration/report.py "$HOME/.cache/umber-frames" --compute dispatches.tsv --skip-blocks 40
```
