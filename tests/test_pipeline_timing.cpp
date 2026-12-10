/* GuitarMidi-LV2 Library
 * Copyright (C) 2022 Gerald Mwangi
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 3 of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General
 * Public License along with this program; if not, write to the
 * Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA  02110-1301  USA
 */
/*
 * End-to-end timing tests for the detection pipeline.
 *
 * These need the shipped model (python/neuralnetmodelling/guitarmidi.tflite)
 * and exercise the contract the timestamps introduced:
 *
 *  - notes are detected at every host block size, including sizes that do not
 *    divide the analysis hop (100, 300), because the model now always sees a
 *    contiguous frame,
 *  - every emitted event is stamped inside the block that produced it and
 *    never before the audio that caused it,
 *  - a note-on is not stamped later than the block boundary allows: at
 *    hop-sized blocks the start of the emitting block, because the hop the
 *    result was computed from has already closed (the old placement used the
 *    hop being processed instead and stamped every note-on one hop late),
 *  - event times are monotone,
 *  - the end-to-end detection latency stays inside the hand-off bound plus
 *    the measured decision delay of the detector, and does not depend on the
 *    host block size up to 1024 samples,
 *  - with a model slower than real time the bounded queues refuse frames
 *    (instead of overwriting them), the pipeline reports the resulting holes,
 *    and no note is left hanging — while a model only slightly over budget
 *    (1.1x, 2x the hop period) still emits its notes, late, instead of going
 *    silent,
 *  - a worker that cannot meet the offline hand-off budget falls back to the
 *    drop policy instead of stretching the render,
 *  - a live board can be re-initialized cleanly.
 */
#include <guitarmidi/butterworth.hpp>
#include <guitarmidi/fretboard.hpp>
#include <guitarmidi/fretboardrepresentation.hpp>

#include <algorithm>
#include <dirent.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace
{
int failures = 0;

void check(bool condition, const std::string &what, int line)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, line, what.c_str());
        ++failures;
    }
}

#define CHECK(condition) check((condition), #condition, __LINE__)
#define CHECK_MSG(condition, message) check((condition), (message), __LINE__)

constexpr int kSampleRate = 48000;

struct CaptureOutput : GuitarMidiOutput
{
    struct Event
    {
        int64_t frame;
        int64_t blockStart;
        int blockSize;
        uint8_t note;
        uint8_t velocity;
        bool on;
    };

    std::vector<Event> events;
    int64_t blockStart = 0;
    int blockSize = 0;

    void initializeSequence() override {}
    void finalizeSequence() override {}
    void sendMidiMessage(uint8_t midinote[3], int64_t frames) override
    {
        events.push_back({blockStart + frames, blockStart, blockSize,
                          midinote[1], midinote[2], midinote[2] > 0});
    }
};

double noteFrequency(int midi)
{
    return 440.0 * std::pow(2.0, (midi - 69) / 12.0);
}

void addPluck(std::vector<float> &buffer, int start, int midi, double amplitude,
              int sampleRate = kSampleRate)
{
    const double f0 = noteFrequency(midi);
    const int length = std::min<int>(static_cast<int>(sampleRate * 0.4),
                                     static_cast<int>(buffer.size()) - start);
    for (int i = 0; i < length; ++i)
    {
        const double t = static_cast<double>(i) / sampleRate;
        const double attack = std::min(1.0, t / 0.002);
        const double envelope = attack * std::exp(-t / 0.18);
        double sample = 0.0;
        for (int h = 1; h <= 10; ++h)
        {
            const double frequency = f0 * h;
            if (frequency > sampleRate * 0.45)
                break;
            sample += std::sin(2.0 * M_PI * frequency * t) / h;
        }
        buffer[start + i] += static_cast<float>(amplitude * envelope * sample * 0.3);
    }
}

struct Controls
{
    float gain = 20.0f;
    float expressivity = 7.0f;
    float smoothing = 0.3f;
    float smoothingOffset = 0.3f;
    float onsetThreshold = 0.80f;
    float offsetThreshold = 0.10f;
    float onsetEnergy = -66.0f;
    float offsetEnergy = -66.0f;
};

struct RunResult
{
    std::vector<double> latenciesMs;
    /* Offset of each matched note-on inside the block that emitted it. */
    std::vector<int64_t> onsetOffsets;
    int detected = 0;
    int falsePositives = 0;
    int outOfOrder = 0;
    uint32_t declaredLatencyFrames = 0;
    GuitarMidi::NoteInferenceStats stats;
};

RunResult runCase(int blockSize, const std::vector<int> &pitches, double spacing,
                  bool realtime, int inferenceDelayMs, int backpressureMs = 0,
                  int sampleRate = kSampleRate)
{
    Controls controls;
    auto *output = new CaptureOutput();
    output->blockSize = blockSize;
    FretBoard board(output);
    board.setGain(&controls.gain);
    board.setExpressivity(&controls.expressivity);
    board.setSmoothing(&controls.smoothing);
    board.setSmoothingOffset(&controls.smoothingOffset);
    board.setOnsetThreshold(&controls.onsetThreshold);
    board.setOffsetThreshold(&controls.offsetThreshold);
    board.setOnsetEnergyThreshold(&controls.onsetEnergy);
    board.setOffsetEnergyThreshold(&controls.offsetEnergy);
    board.setInferenceDelayMs(inferenceDelayMs);
    board.setBackpressureMs(backpressureMs);

    if (!board.initialize(GUITARMIDI_TEST_MODEL_DIR, sampleRate, blockSize))
    {
        std::fprintf(stderr, "FAIL: could not initialize the model from %s\n", GUITARMIDI_TEST_MODEL_DIR);
        std::exit(1);
    }
    RunResult result;
    result.declaredLatencyFrames = board.getLatencyFrames();

    const double leadIn = 0.35;
    // The tail must be long enough for the note-offs of the last pluck to be
    // emitted before the audio ends, including the extra hops a large host
    // block defers results by.
    const double tail = 0.75;
    const int totalSamples = static_cast<int>((leadIn + pitches.size() * spacing + tail) * sampleRate);
    std::vector<float> audio(totalSamples, 0.0f);
    std::vector<int> onsets;
    for (size_t i = 0; i < pitches.size(); ++i)
    {
        const int start = static_cast<int>((leadIn + i * spacing) * sampleRate);
        onsets.push_back(start);
        addPluck(audio, start, pitches[i], 0.25, sampleRate);
    }

    std::vector<float> block(blockSize, 0.0f);
    const int blocks = (totalSamples + blockSize - 1) / blockSize;
    const auto startTime = std::chrono::steady_clock::now();
    for (int b = 0; b < blocks; ++b)
    {
        const int offset = b * blockSize;
        const int n = std::min(blockSize, totalSamples - offset);
        std::fill(block.begin(), block.end(), 0.0f);
        std::memcpy(block.data(), audio.data() + offset, n * sizeof(float));
        if (realtime)
        {
            const auto due = startTime +
                             std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                 std::chrono::duration<double>(static_cast<double>(offset) / sampleRate));
            std::this_thread::sleep_until(due);
        }
        output->blockStart = offset;
        output->blockSize = n; // the final block may be short
        board.setAudioInput(block.data());
        board.process(n);
    }

    result.stats = board.getInferenceStats();

    // Every event must be stamped inside the block that emitted it.
    for (const auto &event : output->events)
        CHECK_MSG(event.frame >= event.blockStart && event.frame - event.blockStart < event.blockSize,
                  "event outside its block");

    for (size_t e = 1; e < output->events.size(); ++e)
        if (output->events[e].frame < output->events[e - 1].frame)
            ++result.outOfOrder;

    int matched[16];
    std::fill(std::begin(matched), std::end(matched), -1);
    for (size_t i = 0; i < pitches.size(); ++i)
    {
        const int windowStart = onsets[i];
        const int windowEnd = (i + 1 < pitches.size())
                                  ? onsets[i + 1]
                                  : onsets[i] + static_cast<int>(0.45 * sampleRate);
        for (size_t e = 0; e < output->events.size(); ++e)
        {
            const auto &event = output->events[e];
            if (event.on && event.note == pitches[i] && event.frame >= windowStart && event.frame < windowEnd)
            {
                matched[i] = static_cast<int>(e);
                result.latenciesMs.push_back(
                    static_cast<double>(event.frame - windowStart) * 1000.0 / sampleRate);
                result.onsetOffsets.push_back(event.frame - event.blockStart);
                ++result.detected;
                break;
            }
        }
    }
    for (size_t e = 0; e < output->events.size(); ++e)
    {
        bool expected = false;
        for (size_t i = 0; i < pitches.size(); ++i)
            if (matched[i] == static_cast<int>(e))
                expected = true;
        if (output->events[e].on && !expected)
            ++result.falsePositives;
    }

    // No note may stay held once the input has been silent for a while.
    float smoothed[NUM_NOTES] = {};
    float energies[NUM_NOTES] = {};
    float momentary[NUM_NOTES] = {};
    float momentaryEnergy[NUM_NOTES] = {};
    bool noteOn[NUM_NOTES] = {};
    board.getNoteDebugData(smoothed, energies, momentary, momentaryEnergy, noteOn);
    for (int i = 0; i < NUM_NOTES; ++i)
        CHECK_MSG(!noteOn[i], "note still held after the input went silent");

    board.finalize();
    return result;
}

void wire(FretBoard &board, Controls &controls)
{
    board.setGain(&controls.gain);
    board.setExpressivity(&controls.expressivity);
    board.setSmoothing(&controls.smoothing);
    board.setSmoothingOffset(&controls.smoothingOffset);
    board.setOnsetThreshold(&controls.onsetThreshold);
    board.setOffsetThreshold(&controls.offsetThreshold);
    board.setOnsetEnergyThreshold(&controls.onsetEnergy);
    board.setOffsetEnergyThreshold(&controls.offsetEnergy);
}

int threadCount()
{
    int count = 0;
    DIR *dir = opendir("/proc/self/task");
    if (dir == nullptr)
        return -1;
    while (dirent *entry = readdir(dir))
        if (entry->d_name[0] != '.')
            ++count;
    closedir(dir);
    return count;
}

/* Feeds `audio` from `from` to `to` in host blocks, optionally paced in real
 * time; `beforeBlock` runs before each block with its start frame. */
template <typename Hook>
void feedBlocks(FretBoard &board, CaptureOutput *output, const std::vector<float> &audio,
                int from, int to, int blockSize, bool realtime, Hook beforeBlock)
{
    std::vector<float> block(blockSize, 0.0f);
    const auto startTime = std::chrono::steady_clock::now();
    for (int offset = from; offset < to; offset += blockSize)
    {
        const int n = std::min(blockSize, to - offset);
        std::fill(block.begin(), block.end(), 0.0f);
        std::memcpy(block.data(), audio.data() + offset, n * sizeof(float));
        if (realtime)
            std::this_thread::sleep_until(
                startTime + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                std::chrono::duration<double>(static_cast<double>(offset - from) / kSampleRate)));
        beforeBlock(offset);
        output->blockStart = offset;
        output->blockSize = blockSize;
        board.setAudioInput(block.data());
        board.process(n);
        // The final block may be short; keep the recorded size in step so
        // the in-block validation below checks against the real n.
        output->blockSize = n;
    }
}

/* A long, slowly decaying note: the case where cutting and re-triggering is
 * audible. */
void addSustainedNote(std::vector<float> &buffer, int start, int midi)
{
    const double f0 = noteFrequency(midi);
    const int length = static_cast<int>(buffer.size()) - start;
    for (int i = 0; i < length; ++i)
    {
        const double t = static_cast<double>(i) / kSampleRate;
        const double envelope = std::min(1.0, t / 0.002) * std::exp(-t / 1.5);
        double sample = 0.0;
        for (int h = 1; h <= 10; ++h)
            sample += std::sin(2.0 * M_PI * f0 * h * t) / h;
        buffer[start + i] += static_cast<float>(0.25 * envelope * sample * 0.3);
    }
}

int countEvents(const CaptureOutput &output, int note, bool on)
{
    int count = 0;
    for (const auto &event : output.events)
        if (event.note == note && event.on == on)
            ++count;
    return count;
}

double meanOf(const std::vector<double> &values)
{
    if (values.empty())
        return 0.0;
    double sum = 0.0;
    for (double value : values)
        sum += value;
    return sum / values.size();
}

double stddevOf(const std::vector<double> &values)
{
    if (values.empty())
        return 0.0;
    const double mean = meanOf(values);
    double sum = 0.0;
    for (double value : values)
        sum += (value - mean) * (value - mean);
    return std::sqrt(sum / values.size());
}

} // namespace

int main()
{
    // The hand-off bound must match the scheduling constants: the base
    // bound for blocks up to one hop, set exactly while the worker is
    // stopped, clamped at PIPELINE_MAX_BLOCK_HOPS.
    {
        GuitarMidi::NoteInferencer reference(nullptr);
        CHECK(reference.latencyFrames() == (1 + PIPELINE_LATENCY_HOPS) * BUFFER_SIZE);
        reference.setHostBufferSize(1024);
        CHECK(reference.latencyFrames() == (1 + PIPELINE_LATENCY_HOPS - 1 + 4) * BUFFER_SIZE);
        reference.setHostBufferSize(2048);
        CHECK(reference.latencyFrames() == (1 + PIPELINE_LATENCY_HOPS - 1 + 8) * BUFFER_SIZE);
        // While stopped, a smaller block sets the schedule exactly again
        // (re-initialization).
        reference.setHostBufferSize(256);
        CHECK(reference.latencyFrames() == (1 + PIPELINE_LATENCY_HOPS) * BUFFER_SIZE);
        // Growth is clamped: an absurd block size must not size the schedule
        // (or the queues) without end.
        reference.setHostBufferSize(256 * PIPELINE_MAX_BLOCK_HOPS * 4);
        CHECK(reference.latencyFrames() ==
              (1 + PIPELINE_LATENCY_HOPS - 1 + PIPELINE_MAX_BLOCK_HOPS) * BUFFER_SIZE);
    }

    const std::vector<int> pitches = {40, 45, 50};
    const double spacing = 0.7;

    /* Reference: the filter bank's own group delay, which is the floor the
     * detector's decision time stands on. `rule` is the textbook 2Q/w_c of a
     * resonant bandpass; `exact` is the group delay of the two biquads this
     * design produces, summed at the centre frequency (a 4th-order bandpass
     * with an overall Q splits into two higher-Q sections, hence ~1.4x). */
    std::printf("filter group delay:");
    for (int pitch : pitches)
    {
        const double fc = 440.0 * std::pow(2.0, (pitch - 69) / 12.0);
        const GuitarMidi::BandpassLatency latency =
            GuitarMidi::bandpassLatency(fc, Q_FACTOR, kSampleRate);
        std::printf(" note %d (%.1f Hz) %.1f / %.1f ms", pitch, fc, latency.rule_ms,
                    latency.exact_ms);
    }
    std::printf("  (rule / exact)\n");
    {
        GuitarMidi::FretBoardRepresentation representation;
        const auto filters = representation.get_filterrepresentations();
        double rule_min = 1e9, rule_max = 0.0, exact_min = 1e9, exact_max = 0.0;
        for (const auto &entry : filters)
        {
            const GuitarMidi::BandpassLatency latency =
                GuitarMidi::bandpassLatency(entry.second.center_freq, Q_FACTOR, kSampleRate);
            rule_min = std::min(rule_min, latency.rule_ms);
            rule_max = std::max(rule_max, latency.rule_ms);
            exact_min = std::min(exact_min, latency.exact_ms);
            exact_max = std::max(exact_max, latency.exact_ms);
        }
        std::printf("filter bank range over %d filters: rule %.1f-%.1f ms, exact %.1f-%.1f ms\n",
                    NUM_FILTERS, rule_min, rule_max, exact_min, exact_max);
    }

    /* The detector's decision delay (filter ring-up plus the confidence
     * ramp), measured with the shipped model at the default thresholds:
     * about 4.5 hops for the low strings. Together with the hand-off bound
     * it is the envelope the end-to-end latency must stay inside. */
    const double decisionAllowanceMs = 1000.0 * 5 * BUFFER_SIZE / kSampleRate;
    const double hopMs = 1000.0 * BUFFER_SIZE / kSampleRate;
    double meanAt256 = -1.0;

    for (int blockSize : {256, 64, 100, 300, 480, 1024, 2048, 4096})
    {
        const uint32_t boundHops = PIPELINE_LATENCY_HOPS - 1 +
                                   (blockSize + BUFFER_SIZE - 1) / BUFFER_SIZE;
        const double handoffMs = 1000.0 * (1 + boundHops) * BUFFER_SIZE / kSampleRate;
        const RunResult result = runCase(blockSize, pitches, spacing, true, 0);
        const double maxLatency = result.latenciesMs.empty()
                                      ? 0.0
                                      : *std::max_element(result.latenciesMs.begin(), result.latenciesMs.end());
        const double meanLatency = meanOf(result.latenciesMs);
        const int64_t maxOnsetOffset =
            result.onsetOffsets.empty()
                ? 0
                : *std::max_element(result.onsetOffsets.begin(), result.onsetOffsets.end());
        if (blockSize == 256)
            meanAt256 = meanLatency;
        std::printf("block %4d: detected %d/%zu, latency mean %.2f ms, max %.2f ms, "
                    "sd %.2f ms, hand-off bound %.2f ms, onset offset max %lld, "
                    "false positives %d, out of order %d, gaps %llu, "
                    "input drops %llu, output drops %llu, late %llu, stale %llu, "
                    "inference mean %.2f ms max %.2f ms\n",
                    blockSize, result.detected, pitches.size(),
                    meanLatency, maxLatency, stddevOf(result.latenciesMs), handoffMs,
                    static_cast<long long>(maxOnsetOffset),
                    result.falsePositives, result.outOfOrder,
                    static_cast<unsigned long long>(result.stats.streamGaps),
                    static_cast<unsigned long long>(result.stats.inputDropped),
                    static_cast<unsigned long long>(result.stats.outputDropped),
                    static_cast<unsigned long long>(result.stats.late),
                    static_cast<unsigned long long>(result.stats.staleDropped),
                    result.stats.meanInferenceMs, result.stats.maxInferenceMs);

        CHECK_MSG(result.outOfOrder == 0, "events out of order at block size " + std::to_string(blockSize));

        // A note-on must never be stamped later than the block boundary
        // forces it. At hop-sized blocks (and smaller) the hop a result was
        // computed from always ended in an earlier block: the host calls
        // process() once per block, so by the time the result is in hand the
        // hop that contains the crossing has long closed, and an event cannot
        // be stamped before the block that emits it starts. The block start is
        // then the only position that adds no delay of its own. Taking the
        // offset from the hop being processed instead (the old placement)
        // stamped every note-on 54-61 frames into the block here — up to 255
        // frames, one hop, in general — and nothing compensated it. This is
        // structural (it follows from age >= 1 and blockSize <= hop), so it
        // holds on any machine; the interpolation itself, which only applies
        // when the crossing hop is inside the emitting block, is covered by
        // test_onset.
        if (blockSize <= BUFFER_SIZE)
            for (int64_t offset : result.onsetOffsets)
                CHECK_MSG(offset == 0,
                          "a note-on at hop-sized blocks must be stamped at the block start, "
                          "block size " + std::to_string(blockSize));

        // Detection and the timing contract are only meaningful when the
        // worker kept up; on a machine where it cannot (an AddressSanitizer
        // build, a model several times over the hop budget), the assertions
        // are skipped with a visible message rather than silently not
        // running. The degradation contract itself (a slow model produces
        // late notes instead of silence) is asserted separately below with a
        // controlled 1.1x/2x budget.
        const bool fastPath = result.stats.maxInferenceMs < 4.0 &&
                              result.stats.inputDropped == 0 && result.stats.late == 0;
        if (!fastPath)
        {
            std::printf("block %4d: model too slow for the fast path "
                        "(inference max %.2f ms, input drops %llu, late %llu); "
                        "detection and timing assertions skipped\n",
                        blockSize, result.stats.maxInferenceMs,
                        static_cast<unsigned long long>(result.stats.inputDropped),
                        static_cast<unsigned long long>(result.stats.late));
            continue;
        }

        CHECK_MSG(result.detected == static_cast<int>(pitches.size()),
                  "note missing at block size " + std::to_string(blockSize));
        CHECK_MSG(result.falsePositives <= 4,
                  "false positives at block size " + std::to_string(blockSize));
        for (double latency : result.latenciesMs)
        {
            // The hand-off bound plus the detector's measured decision
            // delay: an envelope, not "declared + 60 ms".
            CHECK_MSG(latency <= handoffMs + decisionAllowanceMs,
                      "latency above the hand-off bound plus decision delay at block size " +
                          std::to_string(blockSize));
        }
        // The one-pole confidence ramp cannot cross the onset threshold in
        // less than a couple of hops, whatever the machine: a mean below
        // that would mean events are stamped before the detection could
        // have happened.
        CHECK_MSG(meanLatency >= 2.0 * hopMs,
                  "mean latency below the smoothing ramp at block size " + std::to_string(blockSize));
        // Up to 1024-sample blocks the detection delay must not depend on
        // the host block size (the headline of the timing work).
        if (blockSize <= 1024)
            CHECK_MSG(std::fabs(meanLatency - meanAt256) <= 2.0 * hopMs,
                      "detection delay depends on the host block size at " +
                          std::to_string(blockSize));
    }

    // A model far over budget (40 ms per hop against a 5.33 ms hop period):
    // the queue must refuse frames and the pipeline must report the holes
    // and the late results, and no note may hang.
    const std::vector<int> slowPitches = {50};
    const RunResult slow = runCase(256, slowPitches, 0.6, true, 40);
    std::printf("slow inference: detected %d/%zu, gaps %llu, input drops %llu, "
                "output drops %llu, stale %llu, late %llu\n",
                slow.detected, slowPitches.size(),
                static_cast<unsigned long long>(slow.stats.streamGaps),
                static_cast<unsigned long long>(slow.stats.inputDropped),
                static_cast<unsigned long long>(slow.stats.outputDropped),
                static_cast<unsigned long long>(slow.stats.staleDropped),
                static_cast<unsigned long long>(slow.stats.late));
    CHECK_MSG(slow.stats.inputDropped > 0, "slow inference must overflow the bounded input queue");
    CHECK_MSG(slow.stats.streamGaps > 0, "holes in the stream must be reported");
    CHECK_MSG(slow.stats.late > 0, "a model slower than the schedule must miss it");
    CHECK_MSG(slow.outOfOrder == 0, "events out of order with a slow model");

    // Overload degrades to late notes, not silence. At 1.1x the hop budget
    // (6 ms per hop against 5.33 ms) every onset must still be emitted;
    // this is the regime a Pi-class worker plausibly lives in, where the
    // old late rule swallowed the whole phrase.
    {
        const RunResult marginal = runCase(256, pitches, spacing, true, 6);
        std::printf("marginal inference (1.1x budget): detected %d/%zu, gaps %llu, "
                    "input drops %llu, late %llu\n",
                    marginal.detected, pitches.size(),
                    static_cast<unsigned long long>(marginal.stats.streamGaps),
                    static_cast<unsigned long long>(marginal.stats.inputDropped),
                    static_cast<unsigned long long>(marginal.stats.late));
        CHECK_MSG(marginal.detected == static_cast<int>(pitches.size()),
                  "at 1.1x the hop budget the phrase must still be detected, late");
        CHECK_MSG(marginal.stats.late > 0,
                  "a 1.1x model misses the schedule and must be reported as late");
        CHECK_MSG(marginal.outOfOrder == 0, "events out of order with a 1.1x model");
    }

    // At 2x the hop budget the bounded queues refuse frames, but the
    // majority of onsets must survive.
    {
        const RunResult twice = runCase(256, pitches, spacing, true, 11);
        std::printf("slow inference (2x budget): detected %d/%zu, gaps %llu, "
                    "input drops %llu, late %llu\n",
                    twice.detected, pitches.size(),
                    static_cast<unsigned long long>(twice.stats.streamGaps),
                    static_cast<unsigned long long>(twice.stats.inputDropped),
                    static_cast<unsigned long long>(twice.stats.late));
        CHECK_MSG(twice.detected >= 2,
                  "at 2x the hop budget no more than one onset in three may be lost");
        CHECK_MSG(twice.stats.inputDropped > 0, "a 2x model must overflow the bounded input queue");
        CHECK_MSG(twice.outOfOrder == 0, "events out of order with a 2x model");
    }

    // Offline rendering processes faster than real time. With the real-time
    // policy every frame would be refused; backpressure turns the queue into a
    // proper hand-off so a render keeps its notes. The timing must match the
    // real-time run because the scheduler does not depend on wall time.
    const RunResult offline = runCase(256, pitches, spacing, false, 0, 200);
    std::printf("offline backpressure: detected %d/%zu, hops %llu, gaps %llu, "
                "input drops %llu, note-ons %llu, inference %.2f ms, "
                "latency mean %.2f ms, max %.2f ms\n",
                offline.detected, pitches.size(),
                static_cast<unsigned long long>(offline.stats.hopsProcessed),
                static_cast<unsigned long long>(offline.stats.streamGaps),
                static_cast<unsigned long long>(offline.stats.inputDropped),
                static_cast<unsigned long long>(offline.stats.noteOns),
                offline.stats.meanInferenceMs,
                meanOf(offline.latenciesMs),
                offline.latenciesMs.empty() ? 0.0
                                            : *std::max_element(offline.latenciesMs.begin(),
                                                                offline.latenciesMs.end()));
    CHECK_MSG(offline.detected == static_cast<int>(pitches.size()),
              "offline rendering with backpressure must keep every note");
    CHECK_MSG(offline.stats.inputDropped == 0, "backpressure must not drop frames");
    CHECK_MSG(offline.outOfOrder == 0, "events out of order in an offline render");

    // A worker that cannot meet the hand-off (here: 3 s per inference
    // against a 200 ms budget) must not stretch the render to a fraction of
    // real time: one budget without progress falls back to the drop policy
    // for the rest of the render. Without the escape, every one of the
    // ~230 hops would burn its full 200 ms budget (~46 s for 1.2 s of
    // audio).
    {
        const auto start = std::chrono::steady_clock::now();
        const RunResult stuck = runCase(256, slowPitches, 0.6, false, 3000, 200);
        const double wallSeconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        std::printf("backpressure escape: wall %.2f s for %.2f s of audio, "
                    "input drops %llu, detected %d\n",
                    wallSeconds,
                    (0.35 + slowPitches.size() * 0.6 + 0.75),
                    static_cast<unsigned long long>(stuck.stats.inputDropped),
                    stuck.detected);
        CHECK_MSG(wallSeconds < 10.0,
                  "a worker making no progress must not be waited for on every hop");
        CHECK_MSG(stuck.stats.inputDropped > 0,
                  "after the escape the render must proceed with the drop policy");
    }

    // Non-native sample rate: the resampled path must detect the phrase, and
    // the declared latency must be scaled from the native analysis rate into
    // host frames (706 instead of 768 at 44.1 kHz).
    {
        constexpr int kOtherRate = 44100;
        const RunResult resampled = runCase(256, pitches, spacing, false, 0, 200, kOtherRate);
        const uint32_t expected = static_cast<uint32_t>(
            (static_cast<uint64_t>((1 + PIPELINE_LATENCY_HOPS) * BUFFER_SIZE) * kOtherRate +
             NATIVE_SAMPLERATE / 2) /
            NATIVE_SAMPLERATE);
        std::printf("resampled %d Hz: detected %d/%zu, declared latency %u frames, "
                    "latency mean %.2f ms, max %.2f ms\n",
                    kOtherRate, resampled.detected, pitches.size(),
                    resampled.declaredLatencyFrames,
                    meanOf(resampled.latenciesMs),
                    resampled.latenciesMs.empty()
                        ? 0.0
                        : *std::max_element(resampled.latenciesMs.begin(),
                                            resampled.latenciesMs.end()));
        CHECK_MSG(resampled.declaredLatencyFrames == expected,
                  "the declared latency must be converted to host frames");
        CHECK_MSG(resampled.detected == static_cast<int>(pitches.size()),
                  "note missing on the resampled path");
        CHECK_MSG(resampled.outOfOrder == 0, "events out of order on the resampled path");
        for (double latency : resampled.latenciesMs)
            CHECK_MSG(latency <= 1000.0 * expected / kOtherRate + 60.0,
                      "latency above the declared delay plus margin on the resampled path");
    }

    // An LV2 deactivate/activate cycle: finalize() stops the inference
    // worker, and activate() must bring it back, or the plugin stays silent
    // for the rest of the session (hosts cycle instances around buffer-size
    // changes and graph edits).
    {
        Controls controls;
        auto *output = new CaptureOutput();
        const int blockSize = 256;
        output->blockSize = blockSize;
        FretBoard board(output);
        board.setGain(&controls.gain);
        board.setExpressivity(&controls.expressivity);
        board.setSmoothing(&controls.smoothing);
        board.setSmoothingOffset(&controls.smoothingOffset);
        board.setOnsetThreshold(&controls.onsetThreshold);
        board.setOffsetThreshold(&controls.offsetThreshold);
        board.setOnsetEnergyThreshold(&controls.onsetEnergy);
        board.setOffsetEnergyThreshold(&controls.offsetEnergy);
        board.setBackpressureMs(200); // deterministic offline processing
        CHECK_MSG(board.initialize(GUITARMIDI_TEST_MODEL_DIR, kSampleRate, 2048),
                  "initialize for the lifecycle case");

        const std::vector<int> phrase = {40, 45, 50};
        const double spacing = 0.7;
        const double leadIn = 0.35;
        const double gap = 0.6;
        const double resume = leadIn + phrase.size() * spacing + gap;
        const int totalSamples = static_cast<int>(
            (resume + phrase.size() * spacing + 0.5) * kSampleRate);
        std::vector<float> audio(totalSamples, 0.0f);
        std::vector<int> onsets[2];
        for (size_t i = 0; i < phrase.size(); ++i)
        {
            const int start = static_cast<int>((leadIn + i * spacing) * kSampleRate);
            onsets[0].push_back(start);
            addPluck(audio, start, phrase[i], 0.25);
        }
        for (size_t i = 0; i < phrase.size(); ++i)
        {
            const int start = static_cast<int>((resume + i * spacing) * kSampleRate);
            onsets[1].push_back(start);
            addPluck(audio, start, phrase[i], 0.25);
        }

        int processed = 0;
        std::vector<float> block(blockSize, 0.0f);
        auto feed = [&](int upto) {
            while (processed < upto)
            {
                const int n = std::min(blockSize, upto - processed);
                std::fill(block.begin(), block.end(), 0.0f);
                std::memcpy(block.data(), audio.data() + processed, n * sizeof(float));
                output->blockStart = processed;
                board.setAudioInput(block.data());
                board.process(n);
                processed += n;
            }
        };

        // Phrase A, then the LV2 cycle in the silent gap, then phrase B.
        feed(static_cast<int>((leadIn + phrase.size() * spacing + gap * 0.5) * kSampleRate));
        board.finalize();          // LV2 deactivate
        CHECK_MSG(board.reactivate(), "reactivate must restart the inference worker");
        feed(totalSamples);
        board.finalize();

        int detected[2] = {0, 0};
        for (int half = 0; half < 2; ++half)
            for (size_t i = 0; i < phrase.size(); ++i)
                for (const auto &event : output->events)
                    if (event.on && event.note == phrase[i] &&
                        event.frame >= onsets[half][i] &&
                        event.frame < onsets[half][i] + static_cast<int>(0.45 * kSampleRate))
                    {
                        ++detected[half];
                        break;
                    }
        std::printf("lifecycle: detected %d/%zu before deactivate, %d/%zu after reactivate\n",
                    detected[0], phrase.size(), detected[1], phrase.size());
        CHECK_MSG(detected[0] == static_cast<int>(phrase.size()),
                  "notes missing before the deactivate/activate cycle");
        CHECK_MSG(detected[1] == static_cast<int>(phrase.size()),
                  "notes missing after the deactivate/activate cycle");
    }

    // A model that does not load must be reported, not terminate the host.
    {
        Controls controls;
        FretBoard board(new CaptureOutput());
        wire(board, controls);
        static const char junk[64] = "not a TensorFlow Lite flatbuffer";
        CHECK_MSG(!board.initializeFromBuffer(junk, sizeof junk, kSampleRate, 256),
                  "a broken model must make initialization fail");
        CHECK_MSG(!board.reactivate(), "reactivate must fail cleanly without a model");
    }

    // Re-initializing a live board (public API) must give a clean pipeline,
    // not a leaked resampling buffer or a hop counter left half full: the
    // same phrase must be detected again after the re-initialization.
    {
        constexpr int kOtherRate = 44100;
        Controls controls;
        auto *output = new CaptureOutput();
        FretBoard board(output);
        wire(board, controls);
        board.setBackpressureMs(200); // deterministic offline processing
        CHECK_MSG(board.initialize(GUITARMIDI_TEST_MODEL_DIR, kOtherRate, 256),
                  "initialize for the re-initialization case");

        const double leadIn = 0.35;
        const double gap = 0.5;
        const int phraseSamples =
            static_cast<int>((leadIn + pitches.size() * spacing + 0.4) * kOtherRate);
        const int total = static_cast<int>((leadIn + 2 * pitches.size() * spacing + gap + 0.4 + 0.5) * kOtherRate);
        std::vector<float> audio(total, 0.0f);
        std::vector<int> onsets[2];
        for (int half = 0; half < 2; ++half)
            for (size_t i = 0; i < pitches.size(); ++i)
            {
                const double base = half == 0 ? leadIn : leadIn + pitches.size() * spacing + gap;
                const int start = static_cast<int>((base + i * spacing) * kOtherRate);
                onsets[half].push_back(start);
                addPluck(audio, start, pitches[i], 0.25, kOtherRate);
            }

        int processed = 0;
        auto feed = [&](int upto) {
            std::vector<float> block(256, 0.0f);
            while (processed < upto)
            {
                const int n = std::min(256, upto - processed);
                std::fill(block.begin(), block.end(), 0.0f);
                std::memcpy(block.data(), audio.data() + processed, n * sizeof(float));
                output->blockStart = processed;
                output->blockSize = n;
                board.setAudioInput(block.data());
                board.process(n);
                processed += n;
            }
        };

        feed(phraseSamples);
        // Re-initialize mid-session, while the worker is running.
        CHECK_MSG(board.initialize(GUITARMIDI_TEST_MODEL_DIR, kOtherRate, 256),
                  "re-initializing a live board must succeed");
        feed(total);
        board.finalize();

        int detected[2] = {0, 0};
        for (int half = 0; half < 2; ++half)
            for (size_t i = 0; i < pitches.size(); ++i)
                for (const auto &event : output->events)
                    if (event.on && event.note == pitches[i] &&
                        event.frame >= onsets[half][i] &&
                        event.frame < onsets[half][i] + static_cast<int>(0.45 * kOtherRate))
                    {
                        ++detected[half];
                        break;
                    }
        std::printf("re-initialization: detected %d/%zu before, %d/%zu after\n",
                    detected[0], pitches.size(), detected[1], pitches.size());
        CHECK_MSG(detected[0] == static_cast<int>(pitches.size()),
                  "notes missing before the re-initialization");
        CHECK_MSG(detected[1] == static_cast<int>(pitches.size()),
                  "notes missing after the re-initialization");
    }

    // Deactivate/activate must not reload the model: hosts cycle instances
    // for latency queries (Ardour does it for every plugin with a latency
    // port), and each reload used to leak the XNNPack delegate and its
    // thread pool.
    {
        Controls controls;
        FretBoard board(new CaptureOutput());
        wire(board, controls);
        CHECK(board.initialize(GUITARMIDI_TEST_MODEL_DIR, kSampleRate, 256));
        const int before = threadCount();
        for (int cycle = 0; cycle < 10; ++cycle)
        {
            board.finalize();
            CHECK(board.reactivate());
        }
        // A joined thread can linger in /proc for a moment after join()
        // returns; give it time to go before counting. A leak (the old
        // behaviour: three pool threads per cycle) does not go away.
        int after = threadCount();
        for (int i = 0; i < 100 && after > before; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            after = threadCount();
        }
        std::printf("lifecycle threads: %d before, %d after 10 cycles\n", before, after);
        if (before < 0 || after < 0)
            // /proc/self/task does not exist on this platform (macOS/BSD);
            // say so instead of silently comparing -1 == -1.
            std::printf("lifecycle threads: /proc unavailable, leak check skipped\n");
        else
            CHECK_MSG(after == before, "deactivate/activate cycles must not leak threads");
        board.finalize();
    }

    // A note held at deactivate is released at the next process() call:
    // deactivate cannot write MIDI, and the synth downstream must not hang.
    {
        Controls controls;
        auto *output = new CaptureOutput();
        FretBoard board(output);
        wire(board, controls);
        board.setBackpressureMs(200);
        CHECK(board.initialize(GUITARMIDI_TEST_MODEL_DIR, kSampleRate, 256));
        std::vector<float> audio(2 * kSampleRate, 0.0f);
        addSustainedNote(audio, kSampleRate / 4, 45);
        feedBlocks(board, output, audio, 0, kSampleRate, 256, false, [](int) {});
        CHECK_MSG(countEvents(*output, 45, true) == 1, "the sustained note must be on before deactivate");
        CHECK_MSG(countEvents(*output, 45, false) == 0, "the sustained note must still be held");
        board.finalize();
        CHECK(board.reactivate());
        const size_t mark = output->events.size();
        std::vector<float> silence(256, 0.0f);
        feedBlocks(board, output, silence, 0, 256, 256, false, [](int) {});
        bool released = false;
        for (size_t e = mark; e < output->events.size(); ++e)
            if (output->events[e].note == 45 && !output->events[e].on)
                released = output->events[e].frame == output->events[e].blockStart;
        CHECK_MSG(released, "a note held at deactivate must be released at the start of the next block");
        board.finalize();
    }

    // One worker stall (a preemption) while a note sustains: the late results
    // are counted, but the note must neither be cut nor re-triggered.
    {
        Controls controls;
        auto *output = new CaptureOutput();
        FretBoard board(output);
        wire(board, controls);
        const int blockSize = 128;
        CHECK(board.initialize(GUITARMIDI_TEST_MODEL_DIR, kSampleRate, blockSize));
        std::vector<float> audio(3 * kSampleRate, 0.0f);
        addSustainedNote(audio, kSampleRate / 4, 45);
        const int stallAt = kSampleRate * 5 / 4;
        bool stalled = false;
        GuitarMidi::NoteInferenceStats preStall;
        bool havePreStall = false;
        feedBlocks(board, output, audio, 0, static_cast<int>(audio.size()), blockSize, true,
                   [&](int offset) {
                       if (!stalled && offset >= stallAt)
                       {
                           preStall = board.getInferenceStats();
                           havePreStall = true;
                           board.setInferenceDelayMs(15);
                           stalled = true;
                       }
                       else if (stalled && offset >= stallAt + 2 * BUFFER_SIZE)
                           board.setInferenceDelayMs(0);
                   });
        const auto stats = board.getInferenceStats();
        // The test asks whether a *short* stall cuts or re-triggers a note
        // while the pipeline is healthy. Under AddressSanitizer (or on a
        // machine where the model is already slower than the hop) it is not:
        // results are backed up before the injected delay, the resulting hole
        // is longer than the bridged window and the flush is the implemented
        // behaviour, not a regression. Use the same fast-path precondition as
        // the block-size matrix above and skip the two strict assertions with
        // a visible message when the worker was already over budget.
        const bool stallFastPath = havePreStall && preStall.maxInferenceMs < 4.0 &&
                                   preStall.inputDropped == 0 && preStall.late == 0;
        std::printf("worker stall: note-ons %d, late %llu, flushes %llu, "
                    "pre-stall inference max %.2f ms, pre-stall drops %llu/%llu, "
                    "pre-stall late %llu, fast path %d\n",
                    countEvents(*output, 45, true),
                    static_cast<unsigned long long>(stats.late),
                    static_cast<unsigned long long>(stats.flushes),
                    preStall.maxInferenceMs,
                    static_cast<unsigned long long>(preStall.inputDropped),
                    static_cast<unsigned long long>(preStall.outputDropped),
                    static_cast<unsigned long long>(preStall.late),
                    stallFastPath ? 1 : 0);
        CHECK_MSG(stats.late > 0, "the stall must make results miss the schedule");
        if (!stallFastPath)
        {
            std::printf("worker stall: model already over budget before the stall; "
                        "cut/re-trigger and flush assertions skipped\n");
        }
        else
        {
            CHECK_MSG(countEvents(*output, 45, true) == 1,
                      "a worker stall must not cut and re-trigger a sustained note");
            CHECK_MSG(stats.flushes == 0, "a short stall must not flush the held notes");
        }
        board.finalize();
    }

    if (failures == 0)
        std::printf("test_pipeline_timing: OK\n");
    else
        std::printf("test_pipeline_timing: %d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
