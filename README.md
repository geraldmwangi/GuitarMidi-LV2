# GuitarMidi-LV2
![](guitarmidi.png)

A concept for guitar to midi as an lv2 plugin. GuitarMidi-LV2 analyses the signal of a guitar in standard tuning E A D g b e extracts the notes played.
It deploys a bank of butterworth bandpass filters to separate the polyphonic audio into monophonic frequency segments, which are then analysed for multiple fundamental frequencies by a custom neural net.

## Licensing

Project-authored plugin code outside [`python/`](python) is licensed under the GNU General Public License, version 3 any later version, unless a file carries a different notice. Third-party components retain their respective licenses.

Project-authored material in [`python/`](python), including training code, notebooks, model architectures, weights, and converted models, is instead covered by the separate [GuitarMidi Neural-Network Non-Commercial License](python/LICENSE). It allows non-commercial use, modification, and redistribution; bars any use by or for a for-profit organization; and requires contributors to grant the Licensor exclusive commercial rights to their modifications. Third-party and dataset material is excluded and remains subject to its own terms. Confirm dataset rights before redistributing models or derived material.

The installed LV2 bundle includes the GPLv3 and model non-commercial license texts.

## Demo and news
Check out the demo at https://www.lodi-audio.com/plugins/guitarmidi. For general news on my work see https://www.lodi-audio.com

## ArtiString — the commercial version
If you want this technology on **Windows and Linux** with a vastly improved UX and preset support for various guitars, check out [ArtiString](https://www.lodi-audio.com/plugins/artistring) at www.lodi-audio.com.

ArtiString is a VST3 version built on GuitarMidi and features:
* Windows and Ubuntu (Linux) support
* An intuitive, modern interface with a built-in piano roll to see and verify the detected notes in real time
* Presets for various guitars
* LED metering on the parameters to guide you when fine-tuning is needed
* Low latency for real-time performance

It is available for a one-time purchase of 99€ or via rent-to-own (20€/month, owned after 5 months). A free trial is available on the site.

**Please don't use AI to port GuitarMidi-LV2 to Windows, Mac, iOS, Android, or guitar multifx platforms.** It would undercut the business model that funds this project. Training and retraining the neural net comes at a real cost, and without the funding through ArtiString, development of GuitarMidi-LV2 is not sustainable. If you have a use case for such a port, you are welcome to contact me at info@lodi-audio.com so we can find a solution together.

## Support and Feedback
Head to the [forum on my site](https://lodi-audio.com/forum) for support and feedback

# Installation
Packages for Debian/Ubuntu are available at https://github.com/geraldmwangi/GuitarMidi-LV2/releases

# Usage

Your guitarsignal should be clean, no distortion of sort. 
* Tune the guitar to the standard E A D g b e tuning
* Activate the bridge pickup
* Set the input gain on the audio interface to 50%
* Connect the audio in of the guitarmidi plugin to the channel on your interface, to which you guitar is connected. 
* connect the midi out of guitarmidi to a synth plugin 
* first play single notes, adjust the input gain to improve tracking
* successively play more strings/chords
* experiment with the input gain to improve detection
* adjust the Expressivity Range (dB) to your liking: low values make all notes have loud uniform midi velocity. High values increase the dynamic range of the midi notes
The plugin works with any combos of samplerate and buffersizes, though audio with samplerates other than the plugins native 48khz gets resampled with minimal cpu load
# Plugin Parameters
The plugin exposes several LV2 control ports to tune detection behavior. The values below are the `lv2:default` values from `guitarmidi.ttl`, i.e. what a host applies to a new instance; keep the two in sync if you change one.

* **Input Gain (dB)** — [-20.0, 40.0], default `28.0`. Amplifies or attenuates the input signal. The default assumes a quiet pickup; turn it down if your interface already delivers a hot signal.
* **Expressivity Range (dB)** — [0.0, 20.0], default `3.0`. Controls the dynamic range of the velocity output. Higher values expand the range of note velocities; lower values compress them.
* **Onset Smoothing** — [0.0, 0.9], default `0.3`. Smooths the detected note onset signal. Higher values reduce false triggers but delay note starts; this is the control that dominates detection latency.
* **Offset Smoothing** — [0.0, 0.9], default `0.3`. Smooths note release detection. Higher values keep notes held longer and reduce chatter on note endings.
* **Onset Confidence Threshold** — [0.00, 0.99], default `0.95`. Controls how confident the detector must be before sending a note-on event. Increase to reduce spurious onsets, decrease to catch softer playing.
* **Offset Confidence Threshold** — [0.00, 0.99], default `0.30`. Controls how confident the detector must be before sending a note-off event. Increase to make notes release sooner.
* **Onset Level (dBFS)** — [-80.0, 0.0], default `-66.0`. Level the note's fundamental band must reach before an onset is accepted, measured before the Input Gain (so the gain control does not change which notes pass). Raise it to reject quiet notes.
* **Offset Level (dBFS)** — [-80.0, 0.0], default `-66.0`. A held note is released once its band falls below this level.

These controls let you balance sensitivity and stability for your guitar signal and playing style.

The plugin also exposes an output control port **Hand-off Bound** (symbol
`latency`): the pipeline's scheduling bound in frames — the analysis window
plus the worst-case delay of the worker hand-off — scaled to the host sample
rate. It is deliberately *not* designated `lv2:latency` and must not be used
for delay compensation: the end-to-end detection delay also contains the
detector's decision time (filter ring-up plus the confidence ramp), which is
pitch- and threshold-dependent and cannot be described by a static figure.
See [docs/inference-timing.md](docs/inference-timing.md) for how results are
scheduled and what the number includes.

For offline rendering there is an input control port **Free-wheeling**
(`lv2_freewheel`, designation `lv2:freeWheeling`), set by hosts while they
process faster than real time (export, freewheeling; Ardour and mod-host do
this). While it is set the pipeline switches to a bounded hand-off with the
inference worker so the render keeps every note with real-time timing. Hosts
that do not drive the port are covered as well: `run()` calls sustainedly
faster than real time switch the pipeline to the same bounded hand-off
automatically, so an offline render is never silently empty.

# Model description (written with AI)
The neural network model in this project is designed to analyze guitar audio and predict which notes are being played, converting the sound into MIDI data for music production. Here's a simple explanation for non-experts:

## What It Does
Imagine you're listening to a guitar. The model acts like an extremely attentive listener that can "hear" individual notes even when multiple are played together (chords) or when the sound is noisy. It takes raw audio and outputs a list of probabilities for each possible guitar note, telling you how likely each note is to be sounding at that moment.

## How It Works 
The process is like breaking down the guitar sound into manageable pieces and then reassembling them intelligently:

1. **Pre-Processing the Audio**: Before the neural network sees the audio, it's run through a filterbank. This filterbank uses digital filters tuned to the frequencies of guitar notes and their harmonics (overtones). For each of the 13 frets on 6 strings, plus 4 harmonics per note, it creates 148 filtered signals. This turns the raw audio into a kind of "spectrogram" – a visual-like representation of the sound's frequency content over time.

2. **Input to the Model**: The neural network receives this 148x256 "image" (148 frequency bands by 256 time samples) as input.

3. **Feature Extraction**:
   - **Local Contrast Normalization**: It adjusts the input to highlight differences, like making quiet parts stand out against loud ones. Suggested by Gemini
   - **Time Compression**: It compresses the time dimension using convolutional layers to focus on patterns.
   - **Transformer Block**: This is like a smart attention mechanism that looks at relationships between different frequency bands, helping the model understand how notes interact.

4. **String-Aware Processing**: The model splits the data into 6 parallel paths, one for each guitar string. Each path processes its own set of notes:
   - Convolutional layers extract features for each string.
   - "Hollow Neighborhood Suppression" reduces interference from nearby frets (like preventing a note from being confused with its neighbors).
   - It predicts probabilities for each of the 13 frets on that string.

5. **Chord Reasoning**: A 2D convolutional layer looks across all strings simultaneously to understand chord patterns and how notes combine.

6. **Output**: The model combines the per-string predictions into a final output of 37 possible notes (covering the guitar's range from low E to high E). It uses a special "sparse guitar output" layer that maps string/fret combinations to MIDI notes, ensuring only valid guitar notes are predicted. The output is probabilities (0-1) for each note, using multiple softmax activations for multi-label detection (multiple notes can be active at once).
## Latency Measurements
The plugin has a build option WITH_AUDIO_OUTPUT which you can activate to output short blips on the onsets. My measurements show a latency of 4ms for the high open e (330Hz) and 16ms for the low E (82Hz). The higher the note, the lower the latency.

That figure is the detector's onset response. The end-to-end delay from the
audio to the emitted note also contains the analysis hop, the scheduling delay
and the confidence smoothing, and the plugin reports the deterministic
scheduling part on its **Hand-off Bound** output port (a diagnostic figure,
not a compensable `lv2:latency`). `tools/latency_report` measures the whole
chain offline; [docs/inference-timing.md](docs/inference-timing.md) has the
method and the numbers, including a before/after comparison of the old and
the current worker-thread hand-off.

## Key Technical Details 
- **Architecture**: Convolutional Neural Network (CNN) with transformer elements, specialized for guitar.
- **Training**: Uses TensorFlow/Keras, trained on labeled audio data with binary cross-entropy loss (good for multi-label problems).
- **Output Format**: 37-note vector with mixture of softmax probabilities, not a single "best guess."
- **Real-Time Friendly**: Designed to be efficient for audio processing, with techniques like mixed-precision training for GPUs.

In essence, it's a sophisticated pattern-matching system that learns to recognize guitar notes from filtered audio data, much like how your brain recognizes familiar sounds but with math and computers. The model is trained on examples of guitar playing to get better at this task.

### Current Bugs and missing things
* Velocity is not extracted from the audio. All midi notes have max velocity (=127)
* Only notes upto e5 (12th fret on the e-string) are detected. This is due to the current nvme shortage, I only have enough nvme to store 19000 songs with 37 notes
* The plugin detects mostly major and minor chords since those are dominant in the training data
* there is no midi panic control, this is left to the host
* Since a guitar string vibrates with many partial frequencies, it may trigger 2-3 harmonic notes . This will be improved but will always occur then and there



# Donations
You can support the development by donating via [Github Sponsors](https://github.com/sponsors/geraldmwangi)


or my paypal

[![](https://www.paypalobjects.com/en_US/i/btn/btn_donateCC_LG.gif)](https://www.paypal.com/donate/?hosted_button_id=7ELJYWWJ2BKRQ)



# Build
If your distro is not supported by any package at  https://github.com/geraldmwangi/GuitarMidi-LV2/releases:
You will need git, cmake, lv2-dev, x11, cairo and the compiler toolkit
```bash
sudo apt install git cmake build-essential lv2-dev libx11-dev libcairo2-dev
```
* clone this repo to /path/to/GuitarMidi-LV2
* run cmake, make, make install:
```bash
cd GuitarMidi-LV2
git submodule update --init --depth 1
mkdir build
cd build

# either 
cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=~/.lv2 ..
# or if you want to do latency measurements activate the audio output
cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=~/.lv2 -DWITH_AUDIO_OUTPUT=ON ..

cmake --build .
cmake --install .
```
* in ~/.lv2 you should see guitarmidi.lv2

Build options worth knowing: `NUM_INFERENCE_THREADS` (default `0` =
automatic: one core left for the audio thread, capped at 4 — set it
explicitly on small boards) and `RING_BUFFER_SIZE` (queue slack in frames —
how far the inference worker may fall behind before a hop is refused; default
`2`, the MOD build uses `1`).

## Test harness
The core ships a headless test harness that drives the processing pipeline (filterbank + model inference) over many samplerate/blocksize combinations, without a plugin host. Build it with `-DGUITARMIDI_BUILD_TEST_HARNESS=ON` and see [core/test/README.md](core/test/README.md) for usage.

Point your lv2 host to ~/.lv2 (Ardour and Carla will autmatically search in this directory on debian based systems)

## Tests and measurements
`BUILD_TESTS` (default on) builds the unit and pipeline tests and registers them with CTest; `BUILD_TOOLS` (default on) builds the offline measurement tool. Both need the model in `python/neuralnetmodelling/`.

```bash
ctest --test-dir build --output-on-failure

# Per-note latency/jitter of the detection pipeline:
./build/tools/latency_report --model python/neuralnetmodelling --block 300 --realtime 1 --notes 8
```

See [docs/inference-timing.md](docs/inference-timing.md) for what each test covers and the before/after numbers.

### Performance regression checks

`tools/perf/` measures the pipeline against another revision of the repository
instead of a number recorded earlier:

```bash
# Audio thread only, no TensorFlow (fast; also runs on arm64/embedded boards):
./build/tools/perf/dsp_bench --block 256 --hops 50000 --pin --json /tmp/dsp.json

# The whole board with the shipped model:
./build/tools/perf/pipeline_bench --model python/neuralnetmodelling \
    --block 256 --seconds 5 --pin --busy-pace --json /tmp/pipeline.json
```

`tools/perf/run_ab.py` builds a baseline and a head revision, runs them
round-robin and reports the median ratio with a confidence interval; the
`Performance regression` workflow runs it on every pull request. See
[docs/performance-regression.md](docs/performance-regression.md) for the
method, the thresholds and the limitations.

# Acknowledgments
I'd like to thank the team at https://synthtab.dev/ for the great dataset they put out.
Also I should mention Gemini and Claude for helping me learn tensorflow. The ideas of the model are mine truely, except where noted otherwise.
The two AI services helped with the details of the model and its training until I had enough knowledge of tensorflow. Thanks


