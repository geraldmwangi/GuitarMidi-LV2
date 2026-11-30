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
 * You should have received a copy of the GNU Lesser General Public
 * License along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301
 * USA
 */
/*
 * Filter-bank bench: the audio thread's per-hop cost, measured rather than
 * argued about.
 *
 * It drives the real FilterBank with the real fretboard representation, in
 * hop-aligned chunks the way FretBoard does, and reports the per-hop timing -
 * mean, p50, p99, max and the achieved output bandwidth - for the host block
 * sizes and the sample rate of the machine it runs on. `--budget-fraction`
 * turns the run into a check: p99 above a fraction of the block period fails,
 * which is the audio-thread deadline the design promises (the filter bank is
 * the audio thread's own work; inference runs on its own thread).
 *
 * The benches live in the review that motivated this work: on a Pi 5 the old
 * kernel was 105-129 us of a 5.33 ms hop, so this number is what decides
 * whether the audio thread has headroom. Run it on each architecture - the
 * desktop result does not transfer (NEON vs SSE2, FMA, issue width).
 *
 * Usage:
 *   filterbank_bench [--block N] [--hops N] [--ftz] [--budget-fraction F]
 */
#include <guitarmidi/butterworth.hpp>
#include <guitarmidi/filterbank.hpp>
#include <guitarmidi/fretboardrepresentation.hpp>
#include <guitarmidi/denormals.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <string>
#include <vector>

namespace
{
struct Options
{
    int block = BUFFER_SIZE;
    int hops = 3000;
    bool flushToZero = false;
    double budgetFraction = 0.0; // 0 = no check
    /* Seconds between plucks. The default repeats the pipeline tests' phrase;
     * a large value leaves long silences, which is what drives the biquads'
     * decaying states into the subnormal range (the case flush-to-zero is for). */
    double burstPeriod = 0.4;
};

int usage(const char *program)
{
    std::fprintf(stderr,
                 "usage: %s [--block N] [--hops N] [--ftz] [--budget-fraction F]\n"
                 "  --block N            host block size in frames (default %d)\n"
                 "  --hops N             analysis hops to time (default 3000)\n"
                 "  --burst-period S     seconds between plucks (default 0.4; larger\n"
                 "                       leaves the silences that reach subnormals)\n"
                 "  --ftz                enable flush-to-zero before the run\n"
                 "  --budget-fraction F  fail when p99 exceeds F x the block period\n",
                 program, BUFFER_SIZE);
    return 2;
}

/* The same repeating pluck the pipeline tests use: bursts with decaying tails,
 * so the biquads spend time at low levels, which is where denormals and the
 * tail of the per-hop cost live. */
void fillSignal(std::vector<float> &signal, double burstPeriod)
{
    const int total = static_cast<int>(signal.size());
    for (int i = 0; i < total; ++i)
    {
        const double t = static_cast<double>(i) / NATIVE_SAMPLERATE;
        const double burst = std::exp(-std::fmod(t, burstPeriod) / 0.15);
        signal[i] = static_cast<float>(0.3 * burst *
                                       (std::sin(2.0 * M_PI * 196.0 * t) +
                                        0.5 * std::sin(2.0 * M_PI * 392.0 * t)));
    }
}

double percentile(std::vector<double> sorted, double fraction)
{
    if (sorted.empty())
        return 0.0;
    std::sort(sorted.begin(), sorted.end());
    size_t index = static_cast<size_t>(fraction * static_cast<double>(sorted.size()));
    if (index >= sorted.size())
        index = sorted.size() - 1;
    return sorted[index];
}
} // namespace

int main(int argc, char **argv)
{
    Options options;
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        const auto next = [&]() -> const char *
        {
            if (i + 1 >= argc)
                return nullptr;
            return argv[++i];
        };
        if (arg == "--block")
        {
            const char *value = next();
            options.block = value != nullptr ? std::atoi(value) : 0;
        }
        else if (arg == "--hops")
        {
            const char *value = next();
            options.hops = value != nullptr ? std::atoi(value) : 0;
        }
        else if (arg == "--burst-period")
        {
            const char *value = next();
            options.burstPeriod = value != nullptr ? std::atof(value) : 0.0;
        }
        else if (arg == "--ftz")
            options.flushToZero = true;
        else if (arg == "--budget-fraction")
        {
            const char *value = next();
            options.budgetFraction = value != nullptr ? std::atof(value) : 0.0;
        }
        else
            return usage(argv[0]);
    }
    if (options.block < 1 || options.hops < 1 || options.burstPeriod <= 0.0)
        return usage(argv[0]);

    if (options.flushToZero)
        GuitarMidi::enableFlushToZero();

    GuitarMidi::FretBoardRepresentation representation;
    const auto filters = representation.get_filterrepresentations();

    const int total = options.hops * BUFFER_SIZE;
    std::vector<float> signal(total);
    fillSignal(signal, options.burstPeriod);

    float gain_db = 0.0f;
    GuitarMidi::FilterBank bank;
    bank.setup(filters, NATIVE_SAMPLERATE, options.block);
    // process() reads the gain control unconditionally, as the host always
    // supplies it.
    bank.setGain(&gain_db);
    bank.setInput(signal.data());

    // Feed in hop-aligned chunks the way FretBoard::process() does: a chunk
    // never crosses an analysis hop, so every hop is a whole window.
    std::vector<double> times(options.hops);
    std::vector<float> waveform(4);
    int done = 0;
    int hop = 0;
    while (hop < options.hops)
    {
        const int fill = done % BUFFER_SIZE;
        int n = std::min(options.block - (done % options.block), BUFFER_SIZE - fill);
        if (done + n > total)
            n = total - done;

        const auto begin = std::chrono::steady_clock::now();
        bank.process(n, done);
        if ((fill + n) == BUFFER_SIZE)
        {
            // What the pipeline does at a hop boundary: hand the window to the
            // inference queue (here: touch it, as analysisFrame() would).
            (void)bank.analysisFrame();
        }
        const auto end = std::chrono::steady_clock::now();

        done += n;
        if ((fill + n) == BUFFER_SIZE)
        {
            times[hop++] = std::chrono::duration<double, std::micro>(end - begin).count();
        }
        else
        {
            // Partial chunk: charge it to the hop it belongs to.
            times[hop] += std::chrono::duration<double, std::micro>(end - begin).count();
        }
    }

    const double mean = std::accumulate(times.begin(), times.end(), 0.0) /
                        static_cast<double>(times.size());
    const double p50 = percentile(times, 0.50);
    const double p99 = percentile(times, 0.99);
    const double max = *std::max_element(times.begin(), times.end());
    const double block_ms = 1000.0 * options.block / NATIVE_SAMPLERATE;
    const double hop_us = 1000000.0 * BUFFER_SIZE / NATIVE_SAMPLERATE;
    // Each hop writes NUM_FILTERS x BUFFER_SIZE floats (148 KiB).
    const double mib_per_hop =
        static_cast<double>(NUM_FILTERS * BUFFER_SIZE * sizeof(float)) / (1024.0 * 1024.0);
    const double throughput = mib_per_hop / (mean / 1000000.0);

    std::printf("filterbank_bench: block %d hops %d ftz %s\n", options.block, options.hops,
                options.flushToZero ? "on" : "off");
    std::printf("  mean %.2f us  p50 %.2f  p99 %.2f  max %.2f  (hop period %.2f us)\n", mean, p50,
                p99, max, hop_us);
    std::printf("  %.0f%% of the hop, %.1f%% of the %0.2f ms block, %.0f MiB/s out\n",
                100.0 * mean / hop_us, 100.0 * mean / (block_ms * 1000.0), block_ms, throughput);

    // Reference: what the bank costs in delay. `rule` is 2Q/w_c, `exact` is the
    // group delay of the two biquads this design produces at fc (about 1.4x).
    {
        const int open_strings[] = {40, 45, 50, 55, 59, 64};
        std::printf("  group delay:");
        for (int pitch : open_strings)
        {
            const double fc = 440.0 * std::pow(2.0, (pitch - 69) / 12.0);
            const GuitarMidi::BandpassLatency latency =
                GuitarMidi::bandpassLatency(fc, Q_FACTOR, NATIVE_SAMPLERATE);
            std::printf(" %d: %.1f/%.1f ms", pitch, latency.rule_ms, latency.exact_ms);
        }
        std::printf("\n");
        double exact_min = 1e9, exact_max = 0.0;
        for (const auto &entry : filters)
        {
            const GuitarMidi::BandpassLatency latency =
                GuitarMidi::bandpassLatency(entry.second.center_freq, Q_FACTOR, NATIVE_SAMPLERATE);
            exact_min = std::min(exact_min, latency.exact_ms);
            exact_max = std::max(exact_max, latency.exact_ms);
        }
        std::printf("  group delay over %d filters: %.1f-%.1f ms exact (rule/exact per open string)\n",
                    NUM_FILTERS, exact_min, exact_max);
    }

    if (options.budgetFraction > 0.0)
    {
        const double budget_us = options.budgetFraction * block_ms * 1000.0;
        if (p99 > budget_us)
        {
            std::printf("  FAIL: p99 %.2f us is above %.2f us (%0.0f%% of the block period)\n", p99,
                        budget_us, 100.0 * options.budgetFraction);
            return 1;
        }
        std::printf("  OK: p99 within %0.0f%% of the block period (%.2f us)\n",
                    100.0 * options.budgetFraction, budget_us);
    }
    return 0;
}
