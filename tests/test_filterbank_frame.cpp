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
 * Reads the analysis frame the way the model sees it.
 *
 * Regression test for the frame-assembly contract:
 *  - a captured frame is a contiguous, oldest-first window of exactly
 *    BUFFER_SIZE samples per filter, never a wrapped/rotated buffer,
 *  - the frame does not depend on how the caller chunked the audio, as long
 *    as chunks respect the hop boundary (which FretBoard guarantees),
 *  - a frame captured mid-hop (non-zero rolling-buffer offset, the fallback
 *    path of analysisFrame()) is the same linearisation, verified against an
 *    independently produced reference.
 *
 * Before this contract existed the rolling filter buffer was handed to the
 * model directly, so for host block sizes that do not divide BUFFER_SIZE the
 * model saw a window with a discontinuity in the middle, and a chunk crossing
 * the row boundary wrote into the neighbouring filter's row.
 */
#include <guitarmidi/butterworth.hpp>
#include <guitarmidi/filterbank.hpp>
#include <guitarmidi/fretboardrepresentation.hpp>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace
{
int failures = 0;

void check(bool condition, const char *expression, int line)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, line, expression);
        ++failures;
    }
}

#define CHECK(condition) check((condition), #condition, __LINE__)

std::vector<float> makeSignal(int samples)
{
    std::vector<float> signal(samples);
    for (int i = 0; i < samples; ++i)
    {
        const double t = static_cast<double>(i) / 48000.0;
        const double burst = std::exp(-std::fmod(t, 0.4) / 0.15);
        signal[i] = static_cast<float>(
            0.3 * burst * (std::sin(2.0 * M_PI * 196.0 * t) +
                           0.5 * std::sin(2.0 * M_PI * 392.0 * t)));
    }
    return signal;
}

std::vector<float> copyFrame(const GuitarMidi::FilterBank &bank)
{
    const GuitarMidi::AudioBuffer2D frame = bank.get_frame_buffer();
    const int count = frame.num_filters * frame.window_size;
    return std::vector<float>(frame.audio_buffer_2D, frame.audio_buffer_2D + count);
}

} // namespace

int main()
{
    constexpr int kTotal = 48000;
    constexpr int kFrame = BUFFER_SIZE;
    const int samples = kTotal;
    const std::vector<float> signal = makeSignal(samples);

    GuitarMidi::FretBoardRepresentation representation;
    const auto filters = representation.get_filterrepresentations();
    // process() reads the gain control unconditionally, as the host always
    // supplies it in the plugin.
    float gainDb = 0.0f;

    // Reference pass: one hop per call.
    GuitarMidi::FilterBank aligned;
    aligned.setup(filters, 48000, kFrame);
    aligned.setGain(&gainDb);
    aligned.setInput(signal.data());
    std::vector<std::vector<float>> reference;
    for (int offset = 0; offset + kFrame <= samples; offset += kFrame)
    {
        aligned.process(kFrame, offset);
        aligned.captureFrame();
        reference.push_back(copyFrame(aligned));
    }

    // Candidate pass: irregular chunk sizes, clamped to the hop boundary the
    // way FretBoard drives the filter bank.
    GuitarMidi::FilterBank chopped;
    chopped.setup(filters, 48000, kFrame);
    chopped.setGain(&gainDb);
    chopped.setInput(signal.data());
    const int chunkPattern[] = {1, 7, 33, 97, 211, 64, 128};
    int patternIndex = 0;
    int offset = 0;
    size_t hop = 0;
    while (offset < samples)
    {
        const int toHop = kFrame - (offset % kFrame);
        const int wanted = chunkPattern[patternIndex++ % 7];
        const int n = std::min(wanted, std::min(toHop, samples - offset));
        chopped.process(n, offset);
        offset += n;
        if (offset % kFrame == 0 && hop < reference.size())
        {
            chopped.captureFrame();
            const std::vector<float> frame = copyFrame(chopped);
            CHECK(frame == reference[hop]);
            ++hop;
        }
    }
    CHECK(hop == reference.size());

    // The running plugin writes each hop straight into the inference queue's
    // slot (setOutputFrame()) instead of into the rolling buffer and then
    // copying it: the frame must be bit-identical to the internal-buffer path.
    {
        GuitarMidi::FilterBank targeted;
        targeted.setup(filters, 48000, kFrame);
        targeted.setGain(&gainDb);
        targeted.setInput(signal.data());
        std::vector<float> target(NUM_FILTERS * kFrame);
        size_t targetHop = 0;
        for (int offset = 0; offset + kFrame <= samples; offset += kFrame)
        {
            targeted.setOutputFrame(target.data());
            targeted.process(kFrame, offset);
            CHECK(targeted.analysisFrame() == target.data());
            CHECK(std::vector<float>(target.begin(), target.end()) == reference[targetHop]);
            ++targetHop;
        }
        CHECK(targetHop == reference.size());
        // The internal path itself is covered by the reference pass above;
        // after this bank has written into an external frame its rolling
        // buffer holds nothing, which is the point of the external frame.
    }

    // The frame must be the newest window: a signal that stops must decay out
    // of the frame rather than leaving stale samples at the wrong end.
    GuitarMidi::FilterBank silent;
    silent.setup(filters, 48000, kFrame);
    silent.setGain(&gainDb);
    std::vector<float> quiet(samples, 0.0f);
    silent.setInput(quiet.data());
    for (int off = 0; off + kFrame <= samples; off += kFrame)
        silent.process(kFrame, off);
    silent.captureFrame();
    const std::vector<float> zeroFrame = copyFrame(silent);
    for (float value : zeroFrame)
        CHECK(value == 0.0f);

    // Linearisation at a non-zero buffer offset (the case captureFrame()
    // exists for). After hop 1 completes the rolling buffer holds hop 1's
    // outputs; processing k more samples of hop 2 rotates it by k. The
    // analysis frame must then be hop 1's outputs [k..256) followed by hop
    // 2's first k outputs - oldest first. The reference is built from the
    // aligned bank's frames (an independent path): a verbatim copy of the
    // rotated buffer would put the newest samples first and fail.
    {
        constexpr int kPartial = 100;
        GuitarMidi::FilterBank alignedBank;
        alignedBank.setup(filters, 48000, kFrame);
        alignedBank.setGain(&gainDb);
        alignedBank.setInput(signal.data());
        alignedBank.process(kFrame, 0);
        alignedBank.captureFrame();
        const std::vector<float> hop1 = copyFrame(alignedBank);
        alignedBank.process(kFrame, kFrame);
        alignedBank.captureFrame();
        const std::vector<float> hop2 = copyFrame(alignedBank);

        GuitarMidi::FilterBank rotated;
        rotated.setup(filters, 48000, kFrame);
        rotated.setGain(&gainDb);
        rotated.setInput(signal.data());
        rotated.process(kFrame, 0);
        // Feed the first kPartial samples of hop 2 in irregular chunks that
        // do not cross the row boundary, like the producer does.
        for (int off = 0; off < kPartial;)
        {
            const int n = std::min(kPartial - off, (off % 3) + 1);
            rotated.process(n, kFrame + off);
            off += n;
        }
        const float *frame = rotated.analysisFrame(); // offset != 0: linearises
        std::vector<float> expected(kFrame);
        std::vector<float> actual(frame, frame + NUM_FILTERS * kFrame);
        for (int filter = 0; filter < NUM_FILTERS; ++filter)
        {
            const float *row1 = hop1.data() + filter * kFrame;
            const float *row2 = hop2.data() + filter * kFrame;
            std::copy(row1 + kPartial, row1 + kFrame, expected.begin() + 0);
            std::copy(row2, row2 + kPartial, expected.begin() + kFrame - kPartial);
            std::vector<float> got(actual.begin() + filter * kFrame,
                                   actual.begin() + (filter + 1) * kFrame);
            CHECK(got == expected);
        }
    }

    // The vector kernel against an independent scalar reference: the same
    // coefficients from the same design, the same per-sample arithmetic, but
    // one filter at a time, no vectors and no state carried in registers. The
    // two are expected to agree exactly, and to within the FMA contraction a
    // compiler is allowed to apply to the reference - measured 4.5e-5 absolute
    // on a -march=x86-64-v3 build and 0 on the shipped configurations - so the
    // assertion is a tolerance rather than equality.
    {
        struct Reference
        {
            float b0[2], b1[2], b2[2], a1[2], a2[2];
            float s1[2] = {}, s2[2] = {};
        };
        std::vector<Reference> scalar(NUM_FILTERS);
        for (const auto &entry : filters)
        {
            const int fid = entry.second.filter_id;
            const double fc = entry.second.center_freq;
            GuitarMidi::design_butterworth_bandpass_N2(fc, fc / Q_FACTOR, 48000.0,
                                                       scalar[fid].b0, scalar[fid].b1,
                                                       scalar[fid].b2, scalar[fid].a1,
                                                       scalar[fid].a2);
        }

        constexpr float kTolerance = 2e-4f;
        const size_t compared = std::min<size_t>(16, reference.size());
        std::vector<float> frame(NUM_FILTERS * kFrame);
        float worst = 0.0f;
        for (size_t hop_index = 0; hop_index < compared; ++hop_index)
        {
            const float *input = signal.data() + hop_index * kFrame;
            for (int n = 0; n < kFrame; ++n)
            {
                // The gain control is 0 dB in this test, so the filter bank's
                // gain multiply is exact.
                const float x = input[n];
                for (int f = 0; f < NUM_FILTERS; ++f)
                {
                    Reference &r = scalar[f];
                    const float y0 = r.b0[0] * x + r.s1[0];
                    r.s1[0] = r.b1[0] * x - r.a1[0] * y0 + r.s2[0];
                    r.s2[0] = r.b2[0] * x - r.a2[0] * y0;
                    const float y1 = r.b0[1] * y0 + r.s1[1];
                    r.s1[1] = r.b1[1] * y0 - r.a1[1] * y1 + r.s2[1];
                    r.s2[1] = r.b2[1] * y0 - r.a2[1] * y1;
                    frame[f * kFrame + n] = std::fabs(y1);
                }
            }
            for (int i = 0; i < NUM_FILTERS * kFrame; ++i)
            {
                const float diff = std::fabs(frame[i] - reference[hop_index][i]);
                if (diff > worst)
                    worst = diff;
            }
        }
        std::printf("scalar reference vs vector kernel: max |diff| = %.3g over %zu hops\n",
                    static_cast<double>(worst), compared);
        CHECK(worst <= kTolerance);
    }

    if (failures == 0)
        std::printf("test_filterbank_frame: OK (%zu hops compared)\n", reference.size());
    else
        std::printf("test_filterbank_frame: %d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
