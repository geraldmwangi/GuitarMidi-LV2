#pragma once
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
#include <chrono>
#include <cmath>
#include <cstdint>
#include <thread>
#include <guitarmidi/logging.hpp>

#define BUFFER_SIZE 256
#define NATIVE_SAMPLERATE 48000
#define NOTE_OFFSET 40
#define NUM_HARMONICS 4
#define NUM_NOTES 37

#define NUM_STRINGS 6
#define NUM_FRETS 12
#define NUM_NOTE_AUDIO_OUTPUTS 6
#define NUM_AUDIO_OUTPUT_EXTRA_HARMONICS 4

#define Q_FACTOR 6

/* Scheduling bound of the inference pipeline, in analysis hops (BUFFER_SIZE
 * frames each). A result for hop N is emitted at the first completed hop
 * boundary after it arrives, so a worker that keeps up keeps the fast path.
 * If it is not in hand by its scheduled hop it has missed the schedule and is
 * counted as late: it still updates the detection state and may release
 * notes, and it may still start a note when nothing is sounding (see
 * NoteInferencer), so sustained overload degrades to late notes instead of
 * silence. The bound exists to keep a stalled worker from re-triggering held
 * notes, not to compensate the host: the end-to-end detection delay also
 * includes the detector's pitch-dependent decision time, which no static hop
 * count describes, so the pipeline bound is not published as lv2:latency.
 *
 * The bound is PIPELINE_LATENCY_HOPS hops for host blocks up to one hop; for
 * larger blocks it grows with the block size actually observed (see
 * NoteInferencer::setHostBufferSize), because results that are not ready by
 * the end of a process() call can only be drained at the next one: the host
 * sleeps until the next block boundary however fast the worker is.
 *
 * Worst-case hand-off delay in frames is (1 + bound) * BUFFER_SIZE: the
 * analysis window itself plus the scheduling bound. At 48 kHz with
 * BUFFER_SIZE = 256 and 2 hops that is 768 frames ≈ 16 ms; a worker that
 * keeps up emits one hop earlier (512 frames ≈ 10.7 ms).
 */
#define PIPELINE_LATENCY_HOPS 2

/* Largest host block the pipeline will size its schedule for, in analysis
 * hops. Blocks larger than this are processed (the filter bank is driven in
 * hop-sized chunks whatever the block is), but the scheduling bound and the
 * queues stop growing: 64 hops = 16384 frames is past any sane real-time
 * block, and the queues are bounded so a host that announces a huge maximum
 * cannot make the plugin allocate without end. */
#define PIPELINE_MAX_BLOCK_HOPS 64

/* Longest hole in the result stream (hops whose frame or result was refused)
 * that is bridged without releasing the held notes. The smoothers are
 * one-pole filters, so skipping a few hops only delays them; 8 hops is about
 * 43 ms at 48 kHz. A longer hole releases every held note and resets the
 * detection state, because it no longer describes the audio. */
#define PIPELINE_MAX_BRIDGED_HOPS 8
namespace GuitarMidi
{

    /*
    * A 2D audio buffer structure.
        * num_filters: The number of filters used in the audio processing.
        * window_size: The size of the window used for processing the audio buffer.
        * audio_buffer_2D: A pointer to a 2D array that holds the audio data. The dimensions of this array are determined by num_filters and window_size.

    */
    struct AudioBuffer2D
    {
        int num_filters;
        int window_size;
        float *audio_buffer_2D;
    };

    /* 
    * A structure to represent the filter characteristics for a specific note in the guitar fretboard.
    * filter_id: An integer that uniquely identifies the filter associated with a particular note or its overtones.
    * center_freq: A float that represents the center frequency of the filter
    */
    struct FilterRepresentation
    {
        int filter_id;
        float center_freq;
    };

    /**
     * Observable state of the detection pipeline. Everything here is a counter
     * except the inference timings, so a host or a test can tell whether the
     * pipeline kept up with real time instead of guessing from the audio.
     * inputDropped/outputDropped mean the bounded queues refused a frame;
     * streamGaps counts holes the consumer noticed in the frame stamps;
     * staleDropped counts results lost to a pending-queue overflow (such a
     * drop is also counted in streamGaps: it is the same hole, seen from both
     * queues);
     * late counts results that missed their scheduled hop: they updated the
     * detection state and could only start a note when nothing was sounding,
     * so under sustained overload the pipeline degrades to late notes rather
     * than going silent;
     * flushes counts holes too long to bridge, which released every held
     * note; invokeFailures counts interpreter invocations that failed.
     */
    /**
     * Converts a delay expressed in the native (48 kHz) analysis domain to
     * frames of the host timeline. The hand-off bound is a count of 48 kHz
     * samples; a host at 96 kHz needs twice as many frames for the same
     * delay, and 706 instead of 768 at 44.1 kHz.
     */
    /**
     * Pause inside the offline (backpressure) hand-off until `deadline` at the
     * latest; false when the deadline has already passed.
     *
     * These waits used to spin on yield(), which burned a whole core for the
     * duration of a render - the same cores the inference worker and its
     * pool need to make the progress the wait is waiting for. C++20 has no
     * timed atomic wait, and a condition variable would put a mutex in a path
     * the offline heuristic can still reach from the audio thread, so this
     * polls a short sleep instead: bounded overhead, no lock, no inversion.
     */
    inline bool offlineWaitPause(std::chrono::steady_clock::time_point deadline,
                                 std::chrono::microseconds quantum = std::chrono::microseconds(250))
    {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
            return false;
        const auto remaining =
            std::chrono::duration_cast<std::chrono::microseconds>(deadline - now);
        std::this_thread::sleep_for(remaining < quantum ? remaining : quantum);
        return true;
    }

    inline uint32_t nativeToHostFrames(uint32_t nativeFrames, double hostRate,
                                       double nativeRate = NATIVE_SAMPLERATE)
    {
        if (hostRate <= 0.0 || nativeRate <= 0.0)
            return nativeFrames;
        return static_cast<uint32_t>(
            std::lround(nativeFrames * hostRate / nativeRate));
    }

    /**
     * Number of threads for the inference worker's XNNPack pool.
     *
     * `configured` is NUM_INFERENCE_THREADS: an explicit positive value is
     * used as given; 0 means automatic - one core is left for the audio
     * thread (cores - 1), and the pool is capped at 4 so a big desktop does
     * not spawn a crowd either. `hardwareConcurrency` is
     * std::thread::hardware_concurrency(); 0 (unknown) degrades to a single
     * thread.
     */
    inline unsigned int effectiveInferenceThreads(unsigned int configured,
                                                  unsigned int hardwareConcurrency)
    {
        if (configured != 0)
            return configured;
        unsigned int threads = hardwareConcurrency > 2 ? hardwareConcurrency - 1 : 1;
        return threads > 4 ? 4 : threads;
    }

    struct NoteInferenceStats
    {
        uint64_t hopsProcessed = 0;
        uint64_t inputDropped = 0;
        uint64_t outputDropped = 0;
        uint64_t streamGaps = 0;
        uint64_t staleDropped = 0;
        uint64_t late = 0;
        uint64_t flushes = 0;
        uint64_t invokeFailures = 0;
        uint64_t noteOns = 0;
        double meanInferenceMs = 0.0;
        double maxInferenceMs = 0.0;
    };
}