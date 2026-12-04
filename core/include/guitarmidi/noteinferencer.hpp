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
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>
#include <guitarmidi/fretboard_api.hpp>
#include <guitarmidi/common.hpp>
#include <guitarmidi/config.hpp>
#include <guitarmidi/modelinferencer.hpp>
#include <guitarmidi/mpechannelpool.hpp>
#include <guitarmidi/onset.hpp>

namespace GuitarMidi
{
    /**
     * Converts model note predictions into MIDI events.
     *
     * Runs on the audio thread. beginFrame() leases the inference queue slot
     * an analysis hop's output is written into (the filter bank writes it
     * there directly), processHop() publishes it when the hop completes, and
     * results are emitted under a bounded schedule:
     *
     *  - every result carries the hop index it was computed from,
     *  - a result is emitted at the first completed hop boundary after it
     *    arrives, so a worker that keeps up keeps the fast path instead of
     *    paying a fixed hold,
     *  - a result for hop N that is not in hand by its scheduled hop has
     *    missed the schedule and is counted as late. It still updates the
     *    smoothing state and may release notes; it may also start a note
     *    while nothing is sounding, so a worker that is persistently over
     *    budget degrades to late notes instead of silence. The bound is
     *    PIPELINE_LATENCY_HOPS hops plus the host block size in hops,
     *    because a result that is not ready by the end of a process() call
     *    is only drained at the next one. A single worker stall therefore
     *    delays the state by a few hops instead of cutting and
     *    re-triggering every held note,
     *  - a short hole in the result stamps (a refused frame on either queue)
     *    is bridged: the one-pole smoothers simply skip the missing hops. A
     *    hole longer than PIPELINE_MAX_BRIDGED_HOPS means the held notes no
     *    longer describe the audio, so they are released and the smoothers
     *    reset,
     *  - a note-on is placed where the smoothed confidence crossed the onset
     *    threshold inside the hop the result describes, i.e. relative to the
     *    end of that hop — one or more hops before the hop being processed
     *    now — clamped to the start of the current block when that hop ended
     *    in an earlier one (`onsetBasePosition()`).
     *
     * The bound is a scheduling property of the hand-off, not a latency the
     * host can compensate: the end-to-end detection delay also contains the
     * detector's decision time (filter ring-up plus the confidence ramp),
     * which is pitch- and threshold-dependent.
     */
    class NoteInferencer
    {
        /* Host block size in analysis hops. Grows with the blocks actually
         * observed while the worker runs; set exactly while it is stopped. */
        int m_blockHops = 1;
        /* Logical capacity of the pending ring, which holds the results
         * drained in one process() call. The vector below is pre-allocated for
         * exactly this many entries, so growing the schedule never allocates on
         * the audio thread, and one call can queue at most
         * PIPELINE_MAX_BLOCK_HOPS results, so a constant always covers it.
         *
         * It used to be re-derived from the block size on the audio thread,
         * which changed the ring's modulus (head/count are taken modulo it)
         * while entries were still in flight: a wrapped ring was then read in
         * the new layout, consuming stale slots (results never applied, notes
         * triggered from old probabilities). A constant removes the race and
         * the lost results with it. */
        static constexpr int kPendingCapacity =
            PIPELINE_MAX_BLOCK_HOPS + RING_BUFFER_SIZE + PIPELINE_LATENCY_HOPS + 4;
        static_assert(RING_BUFFER_SIZE >= 1,
                      "RING_BUFFER_SIZE is the worker slack in analysis frames and must be at least 1");
        static_assert(kPendingCapacity > PIPELINE_MAX_BLOCK_HOPS,
                      "the pending ring must hold a whole block of results");

        struct PendingResult
        {
            uint64_t stamp = 0;
            float probabilities[NUM_NOTES] = {};
            float energies[NUM_NOTES] = {};
        };

        /* The owning instance's log sink; m_model logs through a copy of it. */
        const Logger m_logger;
        ModelInferencer m_model;

        GuitarMidiOutput *m_midioutput = nullptr;
        float *m_gain_db = nullptr;
        float *m_expressivity_db = nullptr;
        float *m_onset_threshold = nullptr;
        float *m_offset_threshold = nullptr;
        float *m_onset_energy_threshold = nullptr;
        float *m_offset_energy_threshold = nullptr;
        float *m_smoothing = nullptr;
        float *m_smoothing_offset = nullptr;
        float smoothed_onsetoutput[NUM_NOTES] = {0};
        float smoothed_offsetoutput[NUM_NOTES] = {0};
        float smoothed_noteenergies[NUM_NOTES] = {0};
        float smoothed_offsetnoteenergies[NUM_NOTES] = {0};
        float m_momentary_confidences[NUM_NOTES] = {0};
        float m_momentary_noteenergies[NUM_NOTES] = {0};

        int m_backpressureMs = 0;
        /* Consecutive back-pressure budgets that passed without the result
         * stream making progress. A single slow hop (the first invoke after
         * a fresh interpreter warms up XNNPack) must not disable the
         * hand-off; a worker that makes no progress three budgets in a row
         * (hung, or an interpreter that keeps failing) cannot meet it, and
         * the rest of the render falls back to the drop policy instead of
         * burning the budget on every hop. Re-armed by
         * setBackpressureMs(). */
        int m_backpressureStalls = 0;
        bool m_backpressureBroken = false;
        int m_maxAgeHops = PIPELINE_LATENCY_HOPS;
        uint64_t m_hopsProcessed = 0;
        uint64_t m_lastResultStamp = 0;
        bool m_haveLastResultStamp = false;
        /* Atomic because setHostBufferSize() reads it on the audio thread
         * while initialize()/finalize()/reactivate() write it on the host's
         * control thread. */
        std::atomic<bool> m_finalized{true};
        /* Latch for the one-time warning about a block larger than the
         * schedule can grow for. */
        bool m_reportedBlockClamp = false;
        /* Size of the current host block and the last event position emitted
         * in it (sub-hop onset placement keeps event times non-decreasing). */
        int m_blockSize = 1;
        int64_t m_lastEmitPos = -1;
        /* Length of one analysis hop in the frames of this block: BUFFER_SIZE
         * at the native rate, scaled when the host rate differs. Used to place
         * a note-on relative to the end of the hop its result came from. */
        int m_hopFrames = BUFFER_SIZE;
        std::string m_bundle_path;
        const char *m_model_data = nullptr;
        std::size_t m_model_size = 0;
        uint64_t m_staleDropped = 0;
        uint64_t m_late = 0;
        uint64_t m_streamGaps = 0;
        uint64_t m_flushes = 0;
        uint64_t m_noteOns = 0;

        std::vector<PendingResult> m_pending = std::vector<PendingResult>(kPendingCapacity);
        int m_pendingHead = 0;
        int m_pendingCount = 0;

        std::atomic<bool> m_note_on[NUM_NOTES];
        /* The pitch and MIDI channel each tracked note was actually emitted
         * on. A note-off repeats these instead of re-deriving them from the
         * current settings, so a note always ends on the channel it started
         * on. */
        int m_emittedPitch[NUM_NOTES] = {};
        int m_emittedChannel[NUM_NOTES] = {};
        /* MPE output: when on, every sounding note is allocated its own member
         * channel and the channel it started on is released on note-off. */
        bool m_mpeEnabled = false;
        MpeChannelPool m_mpe;
        /* Notes still sounding downstream when the plugin was deactivated.
         * deactivate() cannot write MIDI, so their note-offs go out at the
         * start of the next process() call. */
        bool m_releaseOnResume[NUM_NOTES] = {};
        bool m_haveReleases = false;

        /** Moves finished results into the pending queue and notices gaps. */
        void drainResults(int64_t pos);
        /**
         * Applies the thresholds for one result and emits MIDI at `pos`.
         * `onsetBase` is the end of the hop this result was computed from, in
         * the current block's frames (see onsetBasePosition()); note-ons are
         * placed relative to it, note-offs at `pos`, the hop being processed
         * now. `late` marks a result that missed its schedule: the state is
         * updated and notes may be released, and a note may still be started
         * while nothing is sounding, so overload degrades to late notes
         * instead of silence.
         */
        void applyResult(const float *probabilities, const float *energies, int64_t pos,
                         int64_t onsetBase, bool late = false);
        /** Emits the results that are in hand and whose hop has completed. */
        void emitDueResults(int64_t pos);
        /**
         * Sends the note-off for a tracked note on the pitch and channel it
         * was emitted on, and clears its note-on state.
         */
        void releaseNote(int index, int64_t pos);
        /** Releases every held note and clears the smoothing state. */
        void flushHeldNotes(int64_t pos);
        /** Clears the smoothing and note state without emitting MIDI. */
        void resetDetectionState();
        /** Keeps event times non-decreasing inside a block. */
        int64_t clampEmit(int64_t position);

    public:
        /** Creates a note inferencer connected to the supplied MIDI output.
         * `logger` is the instance's log sink and must outlive this object;
         * nullptr logs nothing. */
        explicit NoteInferencer(GuitarMidiOutput *midioutput, const Logger *logger = nullptr);
        /** Releases the MIDI output owned by the inferencer. */
        ~NoteInferencer()
        {
            if (m_midioutput != nullptr)
                delete m_midioutput;
        }

        /** Loads and initializes the neural-network model. */
        bool initialize(const std::string &bundle_path);
        /** Loads the model from an embedded in-memory buffer. */
        bool initializeFromBuffer(const char *model_data, std::size_t model_size);
        /**
         * Restarts the inference worker after finalize() (an LV2
         * deactivate/activate cycle). Returns false if the model could not
         * be reloaded; a no-op if the worker is still running.
         */
        bool reactivate();
        /**
         * Stops the inference worker (LV2 deactivate). Held notes are
         * remembered and released at the start of the next process() call.
         */
        void finalize();
        /** Returns the MIDI output used for inferred notes. */
        GuitarMidiOutput *getMidiOutput() { return m_midioutput; }

        /** Sets the gain control. */
        void setGain(float *gain) { m_gain_db = gain; }
        /** Sets the MIDI expressivity control. */
        void setExpressivity(float *expressivity) { m_expressivity_db = expressivity; }
        /** Sets the note-on threshold control. */
        void setOnsetThreshold(float *threshold) { m_onset_threshold = threshold; }
        /** Sets the note-off threshold control. */
        void setOffsetThreshold(float *threshold) { m_offset_threshold = threshold; }
        /** Sets the onset smoothing control. */
        void setSmoothing(float *smoothing) { m_smoothing = smoothing; }
        /** Sets the offset smoothing control. */
        void setSmoothingOffset(float *smoothing_offset) { m_smoothing_offset = smoothing_offset; }
        /** Sets the note-on energy threshold control. */
        void setOnsetEnergyThreshold(float *threshold) { m_onset_energy_threshold = threshold; }
        /** Sets the note-off energy threshold control. */
        void setOffsetEnergyThreshold(float *threshold) { m_offset_energy_threshold = threshold; }
        /**
         * Sets MPE output: every sounding note gets its own member channel
         * (2..16) and keeps it until its note-off, so an MPE instrument can
         * apply per-note expression. Off, every note is emitted on channel 1.
         */
        void setMpe(int enabled) { m_mpeEnabled = enabled != 0; }

        /**
         * Tells the inferencer the host's block size, in samples. Results that
         * are not ready by the end of a process() call are only drained at
         * the next one, so the scheduling bound grows with the block size
         * (see m_maxAgeHops), and so do the queues: one call queues a whole
         * block of hops back to back.
         *
         * While the worker is stopped (initial setup, re-initialization) the
         * schedule is set to exactly this size. While it is running —
         * FretBoard::process() reports each block larger than every one seen
         * before — the schedule only grows, and never shrinks: a host that
         * alternates block sizes must not shrink the bound under results
         * that are already in flight. The queue resize is applied
         * immediately when the worker is stopped and deferred to its next
         * restart otherwise (see ModelInferencer::setQueueCapacity).
         *
         * Never allocates: the pending ring is pre-allocated for
         * PIPELINE_MAX_BLOCK_HOPS, which is also the largest block (in hops)
         * this call will size for.
         */
        void setHostBufferSize(int buffer_size);

        /**
         * Tells the inferencer how long one analysis hop is in the host's
         * frames: BUFFER_SIZE at the native rate, fewer/more when the host
         * rate differs and the audio is resampled (235 at 44.1 kHz, 512 at
         * 96 kHz). Only affects where inside a block a note-on is placed (see
         * onsetBasePosition()), not the schedule. Set at setup, before the
         * audio runs.
         */
        void setHopFrames(int frames) { m_hopFrames = frames > 0 ? frames : BUFFER_SIZE; }

        /** Testing/diagnostics hook: lower bound for one inference, in ms. */
        void setInferenceDelayMs(int delay_ms) { m_model.setInferenceDelayMs(delay_ms); }
        /** Opt-in producer wait for room (offline rendering); 0 = never wait.
         * Also re-arms the no-progress escape of the previous render. */
        void setBackpressureMs(int milliseconds)
        {
            m_backpressureMs = milliseconds;
            m_backpressureStalls = 0;
            m_backpressureBroken = false;
            m_model.setBackpressureMs(milliseconds);
        }

        /**
         * Starts a MIDI output sequence before processing a block, and
         * releases the notes that were held when the plugin was deactivated.
         */
        void preprocess();

        /** Completes a MIDI output sequence after processing a block. */
        void postprocess()
        {
            if (m_midioutput)
                m_midioutput->finalizeSequence();
        }

        /**
         * Called once when an analysis hop starts: leases the queue slot the
         * hop's filter-bank output is written into, so the frame never has to
         * be copied (`FilterBank::setOutputFrame`). Returns nullptr when the
         * frame must be dropped; the next processHop() then reports it.
         */
        float *beginFrame() { return m_model.begin_frame(); }

        /**
         * Called once per completed analysis hop. The hop's frame has already
         * been written into the slot beginFrame() returned; this publishes it
         * with the hop's stamp and emits the results that are due. `pos` is
         * the frame offset within the host block at which the hop ended;
         * `blockSize` is the size of that block, used to place note-ons inside
         * it.
         */
        void processHop(int64_t pos, int blockSize);

        /** Worst-case hand-off delay in frames, including the analysis
         * window: the scheduling bound for the host block size observed so
         * far (768 frames at blocks up to 256 samples, 1536 at 1024). This
         * is the pipeline's scheduling bound, not the end-to-end detection
         * delay: the detector's decision time (filter ring-up plus the
         * confidence ramp) is pitch- and threshold-dependent and is not
         * included, which is why it is not published to the host as
         * lv2:latency. */
        uint32_t latencyFrames() const
        {
            return (1 + m_maxAgeHops) * BUFFER_SIZE;
        }

        /** Copies the latest smoothed and momentary confidence and energy values. */
        void getDebugData(float *smoothed_confidences, float *smoothed_energies,
                          float *momentary_confidences, float *momentary_energies,
                          bool *note_on = nullptr,
                          float *smoothed_offset_confidences = nullptr,
                          float *smoothed_offset_energies = nullptr) const;

        /** Pipeline counters and inference timings. */
        NoteInferenceStats getStats() const;

#ifdef WITH_AUDIO_OUTPUT
        float *audio_output;
        /** Sets the optional audio output buffer. */
        void setAudioOutputBuffer(float *output) { audio_output = output; }
#endif
    };
} // namespace GuitarMidi
