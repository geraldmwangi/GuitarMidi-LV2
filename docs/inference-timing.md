# Inference timing: why the queue had to change

The detector runs the neural net on a worker thread and hands results back to the
audio thread. That hand-off used an un-timestamped ring buffer that
overwrote its own unread frames, and the audio thread stamped every result with
the *current* block position. The consequence was not a rare glitch but a
systematic one: note timing depended on how fast the machine happened to run
the model, on the host block size, and on how far the worker had fallen behind.

This document records what was wrong, what the pipeline does now, and the
before/after measurements produced by `tools/latency_report`.

## What was wrong

1. **Results carried no time.** `SpscRingBuffer` stored only the payload. A
   result that surfaced two hops late was indistinguishable from a fresh one,
   and `NoteInferencer::process()` emitted it at the current block's frame
   offset. The plugin also did not expose `lv2:latency`, so the host had
   nothing to compensate.
2. **The producer ignored capacity.** `add_data()` wrote unconditionally and
   wrapped. One input frame is 148 KiB (`37 notes × 4 harmonics × 256`), so a
   wrap while the worker was reading spliced two different moments into one
   analysis window — worse than a dropped note.
3. **The worker spun.** `while (!stop) if (has_new_data()) …` burned a core and
   competed with the audio thread (and with XNNPACK's four workers).
4. **Frames depended on the host block size.** The filter bank wrote into a
   rolling 256-sample buffer and the inferencer sampled it on a `m_frames`
   accumulator, so with 100- or 300-sample blocks the model was handed a
   rotated window; a chunk crossing the row boundary also wrote into the
   neighbouring filter's row.
5. **Nothing reported a hole.** If the model fell behind, the plugin kept
   emitting stale detections and held notes that no longer matched the audio,
   with no counter to say so.

## What the pipeline does now

* **Stamped frames.** `core/include/guitarmidi/ringbuffer.hpp` is a bounded
  SPSC queue of `(stamp, frame)` pairs. `push()` refuses when full instead of
  overwriting; the payload and the stamp are published together with a release
  store and consumed with an acquire load. The capacity is set from the block
  size actually in use (`⌈blockSize/256⌉ + RING_BUFFER_SIZE` frames, rounded
  up to a power of two): one `process()` call queues a whole block of hops
  back to back, so a queue of a fixed small size refused frames at
  4096-sample blocks even with a fast model. `RING_BUFFER_SIZE` is the slack
  on top of that — how far the worker may fall behind before a hop's frame is
  refused — and defaults to 2 frames, i.e. a 4-slot queue (592 KiB) at
  256-sample blocks instead of the 16 slots (2.4 MB) the previous slack of 8
  asked for; the pipeline only ever has one to three frames in flight, so the
  rest was per-instance memory nothing needed. The schedule grows with each
  block larger than every one seen
  before; the queue resize that comes with it is applied immediately while
  the worker is stopped and otherwise deferred to its next restart (an LV2
  deactivate/activate cycle, which hosts perform around buffer-size changes),
  so neither the schedule nor the queues ever scale with a host-announced
  maximum that is never exercised.
* **A bounded schedule.** A result for hop *N* is emitted at the first
  completed hop boundary after the worker delivers it, so a machine that keeps
  up keeps the fast path — results are *not* held for a fixed delay. What is
  fixed is the bound: a result not in hand by its scheduled hop has missed the
  schedule and is counted as `late`. It still feeds the smoothers and may
  release notes, and it may still *start* a note while nothing is sounding —
  so a worker that is persistently over budget (a Pi under load, a model a few
  percent too slow) degrades to late notes instead of going silent, and a
  single worker stall (a preemption) delays the detection state by a few hops
  instead of cutting and re-triggering every held note. The bound is
  `PIPELINE_LATENCY_HOPS` hops for host blocks up to one analysis hop and
  grows with the block size **actually observed**
  (`PIPELINE_LATENCY_HOPS − 1 + ⌈blockSize/256⌉` hops), because a result that
  is not ready by the end of a `process()` call is only drained at the next
  one: the host sleeps until the next block boundary however fast the worker
  is. It deliberately does not grow with a host-announced
  `buf-size:maxBlockLength`, which is often a reserved maximum that is never
  exercised. For blocks up to 256 samples the bound —
  `(1 + PIPELINE_LATENCY_HOPS) × 256` = 768 frames ≈ 16 ms at 48 kHz — is
  reported on the diagnostic `latency` port (see below: it is *not*
  `lv2:latency`).
* **Contiguous frames, produced in place.** `FretBoard::process()` drives the
  filter bank in chunks that end exactly on a hop, so at every hop the
  window is linear; `captureFrame()` only linearises a rolling buffer for a
  caller that feeds unaligned chunks. The model therefore sees the same
  window for every host block size. The filter bank writes each hop's 148 KiB
  frame *directly into the queue slot* the worker will read
  (`FilterBank::setOutputFrame()` with the slot from
  `ModelInferencer::begin_frame()`), so the audio thread writes the frame once
  instead of writing it to a rolling buffer and then copying it into the
  queue: that copy was 296 KiB of memory traffic per hop and it evicted the
  filter bank's own working set every hop. The worker still copies the queued
  frame into the interpreter's input tensor, which is a single contiguous
  read it needs anyway. A slot is only handed out while none of the queued
  frames is overwritten, so a full queue refuses the hop exactly like `push()`
  did.
* **Sub-hop onset placement.** The onset confidence is smoothed with a
  one-pole filter, so the threshold is crossed somewhere between two hops.
  Note-ons are stamped at the interpolated crossing (`onset.hpp`), which lies
  inside the hop the result was computed from — *that* hop's end, one or more
  hops before the hop being processed when the result is applied. Where the
  crossing hop ended in an earlier block than the one emitting the event, the
  block boundary forces the stamp to the start of the current block, the
  earliest time an event can carry. That is the common case: the host calls
  `process()` once per block, so a result is only ever applied in a later
  block than the hop that produced it, and at hop-sized blocks (256 samples,
  and smaller) every note-on is stamped at the start of its block. The
  crossing placement itself is live for the hops after the first in a larger
  block that the worker kept up with, and in offline hand-off mode, where the
  producer waits one hop behind the results. Event times are kept
  non-decreasing inside a block and clamped into it.
  Hops are measured in host frames here (256 at 48 kHz, 235 at 44.1 kHz), so
  the resampled path places the crossing on the host's timeline.
  (Earlier this branch subtracted the offset from the hop being *processed*
  instead of the one the result described, which stamped every note-on one hop
  late — 1.2 ms on the pipeline test's phrase, up to a full hop in general.
  The tables below were measured with that base, so their "after" means are
  ~1–2 ms high; the pipeline test now asserts the corrected placement.)
* **Four filters per instruction.** The bank is 148 biquads. Its coefficients
  and state are stored section-major, filter-minor
  (`m_b0[NUM_SECTIONS][NUM_FILTERS]`, …), so one section's coefficients for
  four filters are contiguous, and the kernel runs a group of four filters
  with the sample loop innermost (`core/include/guitarmidi/simd4.hpp`:
  four-lane NEON, SSE2, or a scalar fallback of the same shape). The group's
  eight state values and ten coefficients stay in registers for the whole
  chunk instead of being loaded and stored once per filter and sample — that
  traffic, not the arithmetic, was the bottleneck. A group is exactly one
  note's harmonics (filter id = note × NUM_HARMONICS + harmonic), which the
  audio-output selection and the waveform capture use to replace their
  per-sample, per-filter branches with one test per group and sample. The
  kernel keeps the scalar operation order and requests no FMA, so the filter
  output is **bit-identical** to the previous implementation on the shipped
  build configurations — checked over 7 M output samples on x86-64
  (`-march=x86-64`) and on a Raspberry Pi 5 (aarch64, gcc 14.2, `-O3`), max
  absolute difference 0. A build that lets the compiler contract FP into FMA
  (this desktop's gcc defaults to `-march=x86-64-v3`) moves the last bits by
  up to 5e-5 absolute per hop, well below the rectified envelope's own scale.
  Measured per 256-sample hop, same source, same machine, before → after:
  desktop x86-64 (24 cores): filter bank 127 → 20 µs, `process(256)`
  114 → 27 µs with the worker stopped and 102 → 27 µs with it live;
  Raspberry Pi 5 (4× A76): filter bank 119 → 78.5 µs, `process(256)`
  122–127 → 85–87 µs with the worker stopped and 197–219 → 140 µs (p50
  142–150 → 92–97 µs) with it live. The Pi's p99 (~1.2 ms) does not move: it
  is the audio thread being preempted by XNNPACK's three pool threads, not
  the filter bank. Latency is unchanged on both machines, because the
  detection path is untouched.

* **The pending ring has a constant capacity.** It holds the results drained in
  one `process()` call and is pre-allocated for
  `PIPELINE_MAX_BLOCK_HOPS + RING_BUFFER_SIZE + PIPELINE_LATENCY_HOPS + 4`
  entries, which one call can never exceed, so the modulus `head`/`count` are
  taken with is fixed. It used to be re-derived from the block size on the
  audio thread, which changed the modulus while entries were wrapped: a
  wrapped ring was then read in the new layout, consuming stale slots (results
  never applied, notes triggered from old probabilities).
* **One logger per instance.** The core has no process-wide logging singleton:
  `FretBoard`, `NoteInferencer`, `ModelInferencer` and `MidiOutputLV2` log
  through a `Logger` front end the instance owns (the LV2 wrapper creates an
  `LV2Logger` per plugin instance and deletes it in `cleanup()`, after the
  board). The previous design kept one global that `setLogger()` deleted out
  from under whoever was using it — a use-after-free when a second instance
  started while the first was logging — and took `std::string` by value, i.e.
  a heap allocation on the audio thread. A log call is now a pointer read and
  a call, and a sink that is absent (the tools, most tests) discards the
  message.
* **The offline wait sleeps.** The back-pressure hand-off used to spin on
  `yield()` for up to its budget on every hop, burning a core for the whole
  render — on the cores the worker needs to produce what it waits for. It now
  pauses for 250 µs between retries (`offlineWaitPause()`), bounded by the same
  budget and with the same no-progress escape. A timed atomic wait does not
  exist in C++20, and a condition variable would put a mutex in a path the
  offline heuristic can still reach from the audio thread.
* **Counters survive instance cycling.** `reset()` (an LV2
  deactivate/activate) discards queued frames but keeps the drop counter:
  hosts cycle instances around buffer-size changes, graph edits and latency
  queries, and zeroing the counter there hid the history it exists to report.
  `resize()` starts a fresh count, since it replaces the slots.
* **A block past the schedule cap says so once.** `process()` still processes
  blocks larger than `PIPELINE_MAX_BLOCK_HOPS` hops (16384 frames at 48 kHz),
  but the schedule, the queues and the pending ring stop growing there, so
  results in such a block are scheduled late. That now logs once per instance
  instead of degrading silently.

* **Flush-to-zero on the audio thread.** The biquads' states decay into the
  subnormal range after a note dies, where every multiply can cost tens to
  hundreds of cycles — worst on aarch64, where the FPCR flush-to-zero bit is
  off by default — so the thread that runs the DSP sets FTZ (and DAZ on x86)
  on its first `process()` call (`denormals.hpp`). It is set from `process()`
  and not from `activate()`, which LV2 does not promise to run on the audio
  thread. Measured on the shipped kernels it makes no difference to the mean or
  p99 on either machine (x86-64 and Pi 5, including a workflow with 8-second
  silences, which is what drives the states subnormal): modern cores handle the
  rare subnormal at a small penalty, so this is insurance rather than a win,
  and it costs two instructions once per instance.
* **Non-48 kHz rates.** The plugin analyses at 48 kHz and resamples anything
  else with zita-resampler, primed with the documented prefill
  (`inpsize()/2 - 1`), which makes the first output sample correspond to the
  first input. `tests/test_resampler_latency.cpp` measures the impulse
  position: with the documented prefill the delay is 0.0–0.1 host frames; the
  `inpsize() - 1` this code used to prime with added half a filter, a constant
  ~0.34 ms at every non-48 kHz rate. The hand-off bound is converted from the
  48 kHz analysis domain into host frames (706 instead of 768 at 44.1 kHz,
  1536 at 96 kHz).
* **Energies travel with their result.** The worker computes the per-note
  energies from the same analysis window as the probabilities and pushes both
  through the result queue, so the energy gate is never fed a frame from a
  later hop. (The consumer used to read the *current* frame's energies
  whatever the result's stamp — a one-hop skew at small blocks, but a skew
  that varied by up to a whole host block at 1024+ and produced phantom
  on/off churn.)
* **Holes are explicit.** A gap in the result stamps (a refused frame on
  either queue, or a result lost to a pending-queue overflow) increments
  `streamGaps`. A hole of up to `PIPELINE_MAX_BRIDGED_HOPS` (8 hops, ~43 ms)
  is bridged — the one-pole smoothers just skip it. A longer one first emits
  the results from before the hole, then releases every held note, resets the
  smoothing state and increments `flushes`.
* **Deactivate/activate cycles work.** `finalize()` stops the inference
  worker but keeps the interpreter, its XNNPack delegate and the model
  loaded; `reactivate()` — wired to the LV2 `activate()` — only restarts the
  thread, with clean detection state. Hosts cycle instances around
  buffer-size changes, graph edits and latency queries (Ardour's
  `latency_compute_run()` does activate/run/deactivate for every plugin with
  a latency port), so this must be cheap: reloading the model each time took
  the GUI thread's time and leaked the delegate with its thread pool. Notes
  still held at deactivate are released at the start of the next
  `process()` call, since deactivate cannot write MIDI.
* **Failures are reported, not fatal.** A model that fails to load, build,
  delegate or allocate — or whose tensor shapes do not match the plugin —
  makes initialization return false; a failed inference skips that result
  (a hole in the stamps) and is counted in `invokeFailures`. Nothing in the
  core terminates the host process.
* **The worker sleeps** on `std::atomic::wait`, woken by the producer, and is
  stopped with an atomic flag and a notification.
* **Observability.** `getInferenceStats()` exposes hops processed, input/output
  drops, stream gaps, stale and late results, flushes, inference failures,
  note-ons and the mean/max inference time. The LV2 output port `latency`
  carries the hand-off bound described above, converted into host frames —
  **as a diagnostic figure, not as `lv2:latency`**: the port deliberately has
  no `lv2:latency` designation, because the end-to-end detection delay also
  contains the detector's decision time (the bandpass ring-up of a low string
  is ~20 ms by itself, plus the confidence ramp to cross the onset threshold),
  which is pitch- and threshold-dependent. A single number cannot describe it,
  so no number is published for hosts to compensate; a host that wants the
  measured delay can run `tools/latency_report` on its own material.

### Backpressure (offline rendering)

0 ms is the real-time policy: refuse the frame and keep the audio deadline.
With that policy an offline render (a host processing as fast as it can) would
outrun the worker and lose everything, so `setBackpressureMs()` switches to a
hand-off: the producer does not let the audio run more than one hop ahead of
the results — exactly the distance a real-time run on a machine that keeps up
settles at — instead of dropping. An offline render then keeps every note,
at real-time timing. The producer never waits for a worker that is not
running (after a deactivate or a failed restart), so a render cannot stall
on it. The wait also has a no-progress escape: three consecutive budgets
without the result stream advancing (a hung worker, an interpreter that keeps
failing) fall back to the drop policy and log once, so a render cannot be
stretched to 37.5 s of wall time per second of audio either.

LV2 has a standard hook for a host to announce that it is rendering offline:
a control input with the `lv2:freeWheeling` designation, which hosts set
during export or freewheeling (Ardour and mod-host both drive it). The plugin
declares it as the optional, not-on-GUI port `lv2_freewheel`; when it goes
high the pipeline switches to the hand-off above, and when it drops the
real-time drop policy returns. Many hosts never drive the port, so the plugin
also detects an offline render on its own: four consecutive `run()` calls at
less than 70% of the block duration cannot come from a host on a clock (it
would drift ahead of its own DAC), and the plugin then switches to the same
bounded hand-off until the pace returns to real time (sixteen consecutive
on-time calls). A freewheel value of 1 engages the hand-off directly; a stale
0 never outranks the observed pace. `setBackpressureMs()` remains the
explicit switch for tools and tests.

## Measurements

`tools/latency_report` feeds synthetic plucks at known sample positions through
the plugin's public `FretBoardAPI` and reports, per note, the delay between the
true onset and the MIDI note-on. It only uses the interface that predates this
work, so the same source builds against the old and the new implementation and
the numbers are directly comparable. Both sides used gain 20 dB, onset
smoothing 0.3, onset confidence 0.8, and a 48 kHz feed. "Before" is master at
the merge base, re-measured for these tables on the same machine as "after"
(its real-time tables reproduce the originally recorded baseline exactly, so
the comparison is same-machine); its timing is nondeterministic by nature, so
the large-block and offline columns move a little between sessions (that is
the bug, not measurement noise).

Mixed phrase (8 plucks, E2…E4):

| block | before: mean / max latency | before: false positives | after: mean / max latency | after: false positives |
|---|---|---|---|---|
| 64 | 29.50 / 38.67 ms | 4 | 26.36 / 34.67 ms | 1 |
| 100 | 41.67 / 72.92 ms | 11 | 26.66 / 35.42 ms | 1 |
| 256 | 35.00 / 43.33 ms | 0 | 24.23 / 31.12 ms | 1 |
| 300 | 31.12 / 42.83 ms | 4 | 25.43 / 31.25 ms | 1 |
| 480 | 34.09 / 45.33 ms | 3 | 28.02 / 40.00 ms | 1 |

Repeated pitch (8 plucks on MIDI 50; standard deviation is timing jitter,
since the pitch is constant — master also produced 15 false positives at
block 100 on this phrase):

| block | before: mean / sd | after: mean / sd |
|---|---|---|
| 64 | 30.34 / 1.66 ms | 25.70 / 1.49 ms |
| 100 | 39.59 / 0.01 ms | 26.12 / 1.67 ms |
| 256 | 35.00 / 2.93 ms | 23.82 / 1.32 ms |
| 300 | 30.34 / 0.01 ms | 25.62 / 1.29 ms |
| 480 | 35.34 / 0.01 ms | 28.41 / 3.33 ms |

High notes (repeated plucks on A4 and E5, blocks 64 and 256) — the case where
master's opportunistic emission was at its best and a fixed hold would have
hurt:

| build | A4 mean / max | E5 mean / max |
|---|---|---|
| before (master) | 20.34–25.67 / 22.02–30.00 ms | 19.50–24.34 / 22.02–29.33 ms |
| this branch, fixed 2-hop hold (historical) | 23.65 / 26.00 ms | 21.65 / 23.98 ms |
| this branch, emit when in hand (as first merged) | 18.32 / 20.67 ms | 16.32 / 18.65 ms |
| current, with sub-hop onset placement | 14.85–17.00 / 16.04–19.35 ms | 13.95–15.10 / 15.08–17.33 ms |

Large host blocks (same mixed phrase): with blocks larger than an analysis hop
a result that is not ready by the end of a `process()` call is only drained at
the next one, so the delay grows with the block and the hand-off bound follows
(1536 frames at 1024, 2560 at 2048):

| block | before: mean / max | after: mean / max | false positives (before / after) |
|---|---|---|---|
| 1024 | 45.67 / 54.00 ms | 36.25 / 43.54 ms | 0 / 1 |
| 2048 | 64.34 / 72.00 ms | 42.92 / 60.10 ms | 0 / 1 |

These sizes matter because an earlier state of this branch got them badly
wrong: a hop-counted bound that ignored the block size dropped half the
results at 1024+ (88 false positives at 1024, 63 at 2048, notes chattering as
the state was flushed every block) — which is why the bound and the pending
queue scale with the block size actually observed.

Offline (block 256, no real-time pacing, through the core API as the tool
drives it):

| build | detected | mean / max latency |
|---|---|---|
| before | 6/6 | 93.45 / 142.67 ms |
| after, real-time policy | 6/6, late | ~430 / ~458 ms |
| after, backpressure | 6/6 | 23.74 / 26.06 ms |

The real-time-policy row is the degradation path, not silence: without
backpressure the unpaced producer fills the bounded queue, the refused frames
stretch the confidence ramp (the smoothers advance once per *applied* result,
not per hop), and every note still comes out — several hundred milliseconds
late, growing with the drop ratio. Plugin users do not see this: the LV2
wrapper detects an offline render from the pace of its `run()` calls and
switches to the hand-off, which is what the backpressure row measures.

The tests and `tools/filterbank_bench` print the filter bank's own group delay
next to those figures, because it is the floor the detector's decision time
stands on. Two numbers, both at the note's centre frequency: the textbook
`2Q/w_c` of a resonant bandpass (`Q/(π·fc)`, 23.2 ms for E2 at Q = 6) and the
exact group delay of the two biquads this design produces, which is ~1.4x that
(32.6 ms for E2) because a 4th-order bandpass with an overall Q splits into two
sections of higher individual Q. The measured latencies sit just above the
exact figure — E2 34.0 ms against 32.6 ms, A2 27.3 against 24.6, D3 20.7
against 18.4 — so the low string's detection delay is essentially its filter's
ring-up plus one to three milliseconds of confidence ramp, while the higher
strings are dominated by the ramp. That is also why the bank's lowest filter
is the slowest part of the detector and why no port can compensate it: a
detector reacts to the envelope crossing a threshold on the way up, it does not
wait for the filter to settle.

Reading the numbers:

* **The block size stops mattering.** Before, the same phrase measured 29.5 ms
  at 64 samples and up to 41.7 ms at 100 samples, with up to 11 phantom notes
  (the rotated/overlapping frames). After, every block size gives effectively
  the same mean; block 480 sits ~3.8 ms higher because its hop boundaries
  quantise event positions more coarsely, not because the pipeline behaves
  differently.
* **The fast path survives.** Emission is no longer held for a schedule: every
  note comes out several milliseconds *earlier* than before at every block
  size, and the high notes that master detected fastest (A4–E5) are detected
  faster still — 14–15 ms on E5 versus master's 19.5–24.3 ms — because the
  frames are contiguous and the results are applied as soon as they exist.
  A fixed 2-hop hold (measured above for comparison) would have cost ~5 ms on
  those notes; that is why emission follows the worker instead of the clock.
* **The delay is bounded and reported.** A result not in hand by
  `PIPELINE_LATENCY_HOPS` is counted as late and, while a note is held,
  cannot start one — a stall therefore delays the state instead of silently
  drifting. The end-to-end delay is *not* compensated by a port: the
  detector's decision time (pitch-dependent) sits on top of the scheduling
  bound, so the `latency` port reports only the hand-off bound and carries no
  `lv2:latency` designation. The tests assert the real contract: the
  end-to-end latency stays within the hand-off bound plus the measured
  decision delay, and up to 1024-sample blocks it does not depend on the
  block size.
* **Overload degrades to late notes, not silence.** A worker a few percent
  over the hop budget used to swallow every onset (at 1.1× the budget two of
  three notes were already lost). A late result may still start a note while
  nothing is sounding, so at 1.1× the hop budget the whole phrase still comes
  out — late and counted — and at 2× the bounded queues refuse frames but the
  majority of onsets survive.
* **Offline rendering stops lying.** Before, results were stamped with the
  block that happened to pop them, so a fast render reported "late" notes with
  an unpredictable lag (93.45 ms mean, 62–143 ms across the phrase in this
  session); now the drop policy is explicit, and backpressure restores
  real-time timing without the clock. A host that never drives
  `lv2:freeWheeling` is detected from the pace of its `run()` calls and gets
  the same hand-off.
* The residual false positive (1 per phrase) is the model's harmonic double,
  which is present at every block size and is a model issue, not a timing one.

## Reproducing

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C build latency_report

# Before/after comparison, from a checkout of the old and the new revision:
./build/tools/latency_report --model python/neuralnetmodelling \
    --block 300 --realtime 1 --notes 8

# Jitter for one pitch:
./build/tools/latency_report --model python/neuralnetmodelling \
    --block 300 --realtime 1 --notes 8 --pitch 50

# High notes (the fast path):
./build/tools/latency_report --model python/neuralnetmodelling \
    --block 256 --realtime 1 --notes 8 --pitch 76

# Offline render (backpressure keeps the notes at real-time timing; without
# it they still come out, late — the degradation path):
./build/tools/latency_report --model python/neuralnetmodelling \
    --block 256 --realtime 0 --notes 6 --pitch 50 --backpressure 200
```

The "before" side of the tables is the merge base (`55b8819`) built the same
way: check it out in a worktree, link or check out `ext/` at the same pin, and
build this tool against the old core with two adaptations — the merge base has
no `setBackpressureMs()` (drop the option), and it logs through the
process-wide `g_logger` singleton this branch has since replaced, so the tool
must define that global (the merge base's `core/test/gmtest.cpp` shows how). Then run the same commands above
without `--backpressure`.

Unit and pipeline tests (CTest):

```bash
ctest --test-dir build --output-on-failure
```

The audio thread's own per-hop cost, which the benches in this document were
produced with:

```bash
# Filter bank only: mean/p50/p99/max per hop, and the deadline check.
./build/tools/filterbank_bench --block 256 --hops 3000 --budget-fraction 0.5

# Same, with long silences between plucks (exercises the subnormal tail) and
# with flush-to-zero forced on:
./build/tools/filterbank_bench --burst-period 8 --ftz
```

On the review machines that reads `mean 20.9 us, p99 23.1 us` per hop at
256-sample blocks on the desktop and `mean 75.6 us, p99 77.9 us` on the Pi 5 —
the filter bank alone, i.e. 0.4 % and 1.4 % of the block. (The before/after
figures above come from the wider A/B harness that also ran the old
implementation; they differ from the bench by a few percent because of the
extra scaffolding around each hop.)

* `test_ringbuffer` — capacity, refusal, ordering, producing a frame in place
  (`slot_for_write()`/`publish()`, the path the filter bank uses: the slot is
  not visible before publish, and a lease is refused exactly when the queue is
  full), the drop counter surviving a `reset()` while `resize()` starts a new
  one, and a threaded SPSC stress run that checks for torn frames and stamps.
* `test_filterbank_frame` — a captured frame is contiguous and identical
  whatever chunk sizes the caller used, including a frame captured mid-hop at
  a non-zero rolling-buffer offset, verified against an independent
  reference, and that a frame written in place into an external output frame
  (the running plugin's path, `setOutputFrame()`) is bit-identical to the
  internal-buffer path.
* `test_onset` — the sub-hop onset placement: mid-ramp, early, near-end,
  no-rise and small-block cases, and the base the offset is subtracted from
  (the end of the hop the result was computed from, invariant to how many hops
  late the result is applied, at the block start when that hop ended in an
  earlier block, scaled to host frames at 44.1 kHz).
* `test_logging` — two boards alive at once each log to their own sink (the
  second instance must not take the first one's away), a board with no sink
  discards its messages, and a default `Logger` is the same as none.
* `test_filterbank_frame` (continued) — the vector kernel against an
  independent scalar reference built from the same coefficient design: the same
  arithmetic one filter at a time, agreeing to within the FMA contraction a
  compiler may apply to the reference (2.5e-5 measured on a
  `-march=x86-64-v3` build, 0 on the shipped configurations).
* `filterbank_bench` — `tools/filterbank_bench` run as a test with its
  audio-thread deadline: p99 of the filter bank's per-hop work must stay under
  half the block period. The bench prints mean/p50/p99/max and the achieved
  output bandwidth, and takes `--block`, `--hops`, `--burst-period`, `--ftz`
  and `--budget-fraction`; CI runs it on x86-64 and on aarch64.
* `test_resampler_latency` — the resampler prefill lands an impulse within
  two host frames of its ideal position at every rate.
* `test_pipeline_timing` — end-to-end: every block size up to 4096 detects
  the phrase, events stay inside their block and in order, a note-on is never
  stamped later than its block boundary forces (at hop-sized blocks, the start
  of the emitting block), the latency stays
  within the hand-off bound plus the measured decision delay and (up to
  1024-sample blocks) is independent of the block size, a model that keeps up
  never misses the schedule, a model at 1.1× the hop budget still emits the
  whole phrase (late), at 2× the majority of onsets survive, a far-over-budget
  model produces drops and gaps without hanging notes, an offline render with
  backpressure keeps every note, a worker that cannot meet the hand-off
  budget falls back to the drop policy instead of stretching the render, the
  resampled 44.1 kHz path detects with a correctly scaled bound, a live board
  can be re-initialized cleanly, and a deactivate/activate cycle keeps the
  plugin working. It also checks that a broken model makes initialization
  fail instead of exiting, that ten deactivate/activate cycles leave the
  thread count unchanged, that a note held at deactivate is released at the
  start of the next block, and that a 15 ms worker stall during a sustained
  note is counted as late without cutting or re-triggering the note.
* `test_lv2_wrapper` — a minimal LV2 host around the plugin's own shared
  library: real `urid:map`/`options` features, port connection by the indices
  parsed from the TTL that matches the build, MIDI events read back out of
  the atom port, the bound port at 48 kHz / 44.1 kHz / without options, that
  it does not scale with an announced (but unused) maximum and grows with the
  blocks actually observed, free-wheeling renders at host block sizes from
  one sample up, auto-detected offline renders for hosts that never drive
  the free-wheeling port (or leave it at NULL), a no-options host running
  larger blocks, and a deactivate/activate cycle through the descriptor. It
  also lints the TTL: no `hardRTCapable`, no `lv2:latency` designation on
  the bound port, and the free-wheeling port declared.

CI runs `ctest` on the default build, the `WITH_AUDIO_OUTPUT` build, the
MOD-style `RING_BUFFER_SIZE=1` build and an AddressSanitizer (clang) build,
plus the `gmtest` rate/block matrix (see
`.github/workflows/cmake-single-platform.yml`).

## Comparing two revisions

`tools/perf/` turns the numbers above into a pull-request check: `dsp_bench`
measures the audio thread without TensorFlow, `pipeline_bench` drives the
whole board with the shipped model, and `tools/perf/run_ab.py` builds a
baseline and a head revision, runs them ABBA on the same machine and reports
the median ratio with a confidence interval. The `Performance regression`
workflow runs it on x86-64 (pipeline) and arm64 (dsp) for every pull request.
See [`performance-regression.md`](performance-regression.md) for the method,
the gated metrics and the limitations (in particular, the arm64 runner is an
architecture proxy, not an embedded board).
