# Performance regression checks

A performance number is only meaningful next to the machine and the revision
it was measured on. That is why this repository has no checked-in microsecond
budget: the pull-request job builds the **merge base** and the **pull request**
itself, measures both on the same runner, and reports the ratio. The baseline
moves with every pull request, so the check does not rot when the runner or
the compiler changes.

The harness lives in [`tools/perf/`](../tools/perf):

| file | what it does |
|---|---|
| `dsp_bench.cpp` | audio thread only: the real filter bank, hop-aligned framing, the 148 KiB frame written in place into a real `SpscRingBuffer` slot, and a worker thread consuming it. No TensorFlow, so it builds in seconds and runs on arm64. The worker spins by default (the bench is unpaced, so a sleeping worker cannot drain fast enough); `--worker-sleep` restores the plugin's sleeping worker. |
| `pipeline_bench.cpp` | the whole board through `FretBoardAPI`, with the shipped model: filter bank, resampling, `NoteInferencer` scheduling, the `ModelInferencer` queues and TFLite inference on the worker. |
| `compare.py` | pairs the rounds, computes the median head/baseline ratio and a bootstrap interval, and applies the thresholds. |
| `run_ab.py` | the orchestrator: copies the harness into the baseline tree, builds both, runs the ABBA rounds, calls `compare.py`. |
| `.github/workflows/performance.yml` | runs `run_ab.py` for pipeline (x86_64) and dsp (arm64) on every pull request. |

## Why relative, and why ABBA

The first version of a check like this compares one number from the pull
request with one number recorded somewhere earlier. That fails in two ways: the
recorded number was measured on a different machine, and a shared runner's
speed drifts within a job. Both produce a false regression (or hide a real
one).

`run_ab.py` avoids that:

* The baseline is the **merge base** of the target branch and the pull
  request head, not the branch tip: the question is what the pull request
  changes, so commits that landed on the target branch after the branch
  point are measured on neither side.
* It **copies `tools/perf/` into the baseline tree** and appends
   `add_subdirectory(perf)` to that tree's `tools/CMakeLists.txt`. The
   baseline commit normally predates the harness, so without this the two
   sides would be measured by different code. The harness is deliberately
   limited to interfaces that predate it (`FretBoardAPI`, `FilterBank`,
   `SpscRingBuffer`), which is what lets it compile into an older revision.
* It configures both trees with **identical flags**: Release (`-O3`,
   `NDEBUG`), no `-march`, the flags a packaged build gets. The two
   architectures of the job are separate on purpose: the filter bank is
   NEON on arm64 and SSE2 on x86-64, and a desktop result does not transfer.
* A round is an **ABBA crossover**: baseline, head, head, baseline. Each side
   runs once in each position, so a machine whose clock or co-tenant changes
   between processes penalises both sides equally. Odd rounds start with the
   other side. The two runs of a side are combined with `min` by default: on a
   machine that switches between a fast and a slow state, the minimum is the
   run that saw the code's own cost, and contention only ever makes a run
   slower.
* The primary metric is **thread CPU time**, not wall time. Preemption by a
   co-tenant is not a property of the code and moves both sides; the audio
   deadline is still reported as wall time and as a share of the block
   period. The DSP harness pins the audio thread and its worker to two
   distinct physical cores (and refuses to let the inference pool share the
   audio core) because otherwise the scheduler sometimes packs them onto one
   core and doubles the measured cost. `pipeline_bench` can do the same with
   `--pin`.
* `compare.py` pairs round *N* of the baseline with round *N* of the head and
   gates on the **lower bound of a 95 % bootstrap interval** over the median
   ratio. A noisy median is not a regression; only a change the rounds agree
   on is.

## What is gated

`dsp` (arm64 and usable locally):

| metric | threshold | gated |
|---|---|---|
| audio-thread block CPU, p50 | 5 % | yes |
| audio-thread block CPU, p99 | 10 % | yes |
| audio-thread block wall, p99 | 20 % | no |
| mean CPU / block period | 10 % | yes |
| filter-bank hop CPU, p50 | 5 % | yes |

`pipeline` (x86_64):

| metric | threshold | gated |
|---|---|---|
| audio-thread block CPU, p50 | 5 % | yes |
| audio-thread block CPU, p99 | 10 % | yes |
| audio-thread block wall, p99 | 20 % | no |
| mean wall / block period | 10 % | yes |
| worker inference mean | 15 % | no |
| late results per hop | 25 % | no |

The inference and late metrics are report-only because they are dominated by
TFLite/XNNPACK thread placement and by the model, not by the code under
review. A model change still shows up in them, which is useful to see.

Thresholds can be overridden without editing the script:

```bash
python3 tools/perf/compare.py \
    --base-dir  perf-results/dsp/base \
    --head-dir  perf-results/dsp/head \
    --threshold block_cpu_us_p50=0.08 \
    --no-gate late_per_hop
```

## Running it locally

The same script the workflow runs works against a worktree:

```bash
# Baseline = where the pull request branched from
git worktree add /tmp/guitarmidi-base $(git merge-base origin/master HEAD)

# Audio-thread harness: fast, no TensorFlow
python3 tools/perf/run_ab.py \
    --base-dir /tmp/guitarmidi-base --head-dir . \
    --bench dsp --rounds 7 --out perf-results

# Whole board (builds TensorFlow twice unless it is already cached)
python3 tools/perf/run_ab.py \
    --base-dir /tmp/guitarmidi-base --head-dir . \
    --bench pipeline --rounds 7 --out perf-results
```

`run_ab.py` keeps each tree's `build-perf/` directory, so a second run only
rebuilds what changed. The raw reports are one JSON per run under
`perf-results/<bench>/{base,head}/`; `summary.md` is the Markdown the
workflow publishes, and `summary.json` is the same data.

For the pipeline bench `run_ab.py` passes `--busy-pace --pin` by default: the
audio thread spins to its block deadline and is pinned to a core the
inference pool is kept off, which removes the 2x swing a sleeping audio thread
shows on a desktop with an on-demand CPU governor. Pass `--realistic-pace` to
run the other configuration (sleep to the clock, no pinning) when the
interaction with the host's scheduling is the question rather than the cost.

Both harnesses can also be run directly, which is what to do when the
question is narrower than a full comparison:

```bash
./build/tools/perf/dsp_bench --block 256 --hops 50000 --pin --json /tmp/dsp.json
./build/tools/perf/pipeline_bench --model python/neuralnetmodelling \
    --block 256 --seconds 5 --pin --busy-pace --json /tmp/pipeline.json
```

## Reading the result

A ratio above 1.00 is slower. `inconclusive` means the median moved beyond the
threshold but the rounds disagree enough that the interval crosses it. That is
not a failure: on a four-core shared runner a 5 % threshold with seven rounds
will often be inconclusive for a 6 % change, and the job deliberately prefers
a missed small regression to a false failure. A change that is consistently
slower in every round (the case a real algorithmic regression produces) gives
a tight interval and fails the job.

The job fails with exit status 1 when a gated metric is a confirmed
regression. Measurement failures exit 2.

## Limitations

* **The arm64 runner is not an embedded board.** It is a proxy for the
  architecture (NEON, issue width, no `-march`), not for a Cortex-A35 at
  1.3 GHz. The DSP harness is the one to run on the target itself; the same
  binary and the same comparison work over ssh, and the numbers are only valid
  against the same board. A Dwarf-class board's absolute numbers are in
  [`inference-timing.md`](inference-timing.md) and the review it references.
* **The pipeline job measures the shipped model.** A pull request that changes
  `guitarmidi.tflite` changes the inference cost, which is real, but it also
  makes the run less comparable. Pass `--model` to both sides' binary (or a
  fixed model directory) to isolate the plugin's own overhead.
* **Dependency pins are reused.** The baseline worktree symlinks `ext/` from
  the head checkout. If a pull request changes a submodule pin, the workflow
  warns; the comparison then measures the plugin's source, not the dependency
  change.
* **The harness must keep compiling against old revisions.** Prefer the
  public interfaces (`FretBoardAPI`) and the stable core types. Adding a new
  API use is fine for future pull requests, but it breaks the baseline of the
  pull request that introduces it; `run_ab.py` will report the compile error.
* **Wall-clock tails are noisy by nature.** The p99 wall figure is reported
  to show headroom but is not gated on the pipeline, where it is dominated by
  scheduling of the whole machine.
