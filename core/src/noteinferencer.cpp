#include <guitarmidi/noteinferencer.hpp>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <chrono>
#include <thread>

namespace GuitarMidi
{

    NoteInferencer::NoteInferencer(GuitarMidiOutput *midioutput, const Logger *logger)
        : m_logger(logger != nullptr ? *logger : Logger()),
          m_model(&m_logger),
          m_midioutput(midioutput)
    {
        for (auto &note_on : m_note_on)
            note_on.store(false, std::memory_order_relaxed);
    }

    bool NoteInferencer::initialize(const std::string &bundle_path)
    {
        if (m_midioutput)
            m_midioutput->initializeSequence();
        m_bundle_path = bundle_path;
        m_model_data = nullptr;
        // A worker that failed to start counts as finalized: reactivate()
        // then retries the load instead of reporting a running pipeline.
        m_finalized = !m_model.initialize(bundle_path);
        if (!m_finalized)
        {
            // A fresh session starts from a clean slate, also when this
            // re-initializes a board that was already running.
            resetDetectionState();
            m_pendingHead = 0;
            m_pendingCount = 0;
            m_haveLastResultStamp = false;
            m_lastResultStamp = 0;
        }
        return !m_finalized;
    }

    bool NoteInferencer::initializeFromBuffer(const char *model_data, std::size_t model_size)
    {
        if (m_midioutput)
            m_midioutput->initializeSequence();
        m_bundle_path.clear();
        m_model_data = model_data;
        m_model_size = model_size;
        m_finalized = !m_model.initializeFromBuffer(model_data, model_size);
        if (!m_finalized)
        {
            resetDetectionState();
            m_pendingHead = 0;
            m_pendingCount = 0;
            m_haveLastResultStamp = false;
            m_lastResultStamp = 0;
        }
        return !m_finalized;
    }

    bool NoteInferencer::reactivate()
    {
        // finalize() stopped the worker, but LV2 hosts deactivate and
        // activate instances around buffer-size changes, graph edits and
        // latency queries, and expect the plugin to work afterwards. The
        // interpreter is still loaded, so this only restarts the thread; the
        // model is loaded again only if it never loaded in the first place.
        // The stamps continue where the producer is, and
        // m_haveLastResultStamp is cleared so the first result after the
        // restart is not mistaken for a gap.
        if (!m_finalized)
            return true;
        bool ok = m_model.restart();
        if (!ok)
            ok = m_model_data != nullptr
                     ? m_model.initializeFromBuffer(m_model_data, m_model_size)
                     : m_model.initialize(m_bundle_path);
        if (!ok)
            return false;
        m_finalized = false;
        resetDetectionState();
        m_pendingCount = 0;
        m_pendingHead = 0;
        m_haveLastResultStamp = false;
        m_lastResultStamp = 0;
        return true;
    }

    void NoteInferencer::finalize()
    {
        m_model.finalize();
        m_finalized = true;
        // deactivate() cannot write MIDI: remember what is still sounding
        // downstream and release it at the start of the next process().
        for (int i = 0; i < NUM_NOTES; ++i)
        {
            if (m_note_on[i].load(std::memory_order_relaxed))
            {
                m_releaseOnResume[i] = true;
                m_haveReleases = true;
                m_note_on[i].store(false, std::memory_order_relaxed);
            }
        }
        m_pendingCount = 0;
        m_pendingHead = 0;
        if (m_midioutput)
            m_midioutput->finalizeSequence();
    }

    void NoteInferencer::setHostBufferSize(int buffer_size)
    {
        if (buffer_size < 1)
            buffer_size = BUFFER_SIZE;
        const int block_hops = std::min((buffer_size + BUFFER_SIZE - 1) / BUFFER_SIZE,
                                        PIPELINE_MAX_BLOCK_HOPS);
        // While the worker runs this is the observed-growth path (called by
        // FretBoard::process for each block larger than every one seen
        // before): the schedule only grows. While the worker is stopped it
        // is the setup path and sets the schedule exactly.
        if (!m_finalized.load(std::memory_order_acquire) && block_hops <= m_blockHops)
            return;
        if (buffer_size > PIPELINE_MAX_BLOCK_HOPS * BUFFER_SIZE && !m_reportedBlockClamp)
        {
            // The schedule, the queues and the pending ring stop growing at
            // PIPELINE_MAX_BLOCK_HOPS: a bigger block still processes (the
            // filter bank is driven in hop-sized chunks), but its results are
            // scheduled against the capped bound and the excess hops are
            // counted as late. Say so once instead of degrading silently.
            m_reportedBlockClamp = true;
            m_logger.error("Block size %d exceeds the %d-hop schedule cap; results in such "
                           "blocks are scheduled late.\n",
                           buffer_size, PIPELINE_MAX_BLOCK_HOPS);
        }
        m_blockHops = block_hops;
        m_maxAgeHops = PIPELINE_LATENCY_HOPS - 1 + block_hops;
        // One call queues block_hops frames back to back; RING_BUFFER_SIZE
        // is the slack for a worker that is momentarily behind. Applied
        // immediately while the worker is stopped, deferred to its next
        // restart otherwise.
        m_model.setQueueCapacity(static_cast<std::size_t>(block_hops + RING_BUFFER_SIZE));
    }

    void NoteInferencer::preprocess()
    {
        m_lastEmitPos = -1;
        if (m_midioutput)
            m_midioutput->initializeSequence();
        if (!m_haveReleases)
            return;
        for (int i = 0; i < NUM_NOTES; ++i)
        {
            if (m_releaseOnResume[i])
            {
                releaseNote(i, 0);
                m_releaseOnResume[i] = false;
            }
        }
        m_haveReleases = false;
    }

    void NoteInferencer::resetDetectionState()
    {
        for (int i = 0; i < NUM_NOTES; ++i)
        {
            m_note_on[i].store(false, std::memory_order_relaxed);
            smoothed_onsetoutput[i] = 0.0f;
            smoothed_offsetoutput[i] = 0.0f;
            smoothed_noteenergies[i] = 0.0f;
            smoothed_offsetnoteenergies[i] = 0.0f;
            m_momentary_confidences[i] = 0.0f;
            m_momentary_noteenergies[i] = 0.0f;
        }
        m_mpe.reset();
    }

    void NoteInferencer::flushHeldNotes(int64_t pos)
    {
        // clampEmit, not the raw position: the flush can happen after a
        // result that was already emitted later in this block, and a result
        // from after the hole may then start a note at an earlier onset base.
        // Stamping the releases at the raw position made the event times go
        // backwards inside one block.
        for (int i = 0; i < NUM_NOTES; ++i)
        {
            if (m_note_on[i].load(std::memory_order_relaxed))
            {
                releaseNote(i, clampEmit(pos));
            }
        }
        resetDetectionState();
    }

    void NoteInferencer::drainResults(int64_t pos)
    {
        float result[NUM_NOTES * 2];
        uint64_t stamp = 0;
        const int capacity = kPendingCapacity;
        while (m_model.get_model_output(result, stamp))
        {
            if (m_haveLastResultStamp && stamp != m_lastResultStamp + 1)
            {
                // The inference stream skipped hops: a frame was refused on
                // the way in or a result on the way out. A short hole is
                // bridged (the smoothers just skip it); a long one means the
                // held notes no longer describe the audio, so release them —
                // after emitting the results from before the hole.
                ++m_streamGaps;
                const bool ordered = stamp > m_lastResultStamp;
                const uint64_t hole = ordered ? stamp - m_lastResultStamp - 1 : 0;
                if (!ordered || hole > PIPELINE_MAX_BRIDGED_HOPS)
                {
                    emitDueResults(pos);
                    flushHeldNotes(pos);
                    m_pendingCount = 0;
                    m_pendingHead = 0;
                    ++m_flushes;
                }
            }
            m_lastResultStamp = stamp;
            m_haveLastResultStamp = true;

            // Results older than the current hop are due anyway: emit them to
            // make room before giving up on one.
            if (m_pendingCount == capacity)
                emitDueResults(pos);
            if (m_pendingCount == capacity)
            {
                // Still full: drop the oldest. Nothing detects this hole
                // beyond the counters — it is counted here and again as a
                // stream gap below, because it is the same hole seen from
                // both queues; the stale result is simply never applied and
                // the smoothers bridge the missing hop like any short hole.
                m_pendingHead = (m_pendingHead + 1) % capacity;
                --m_pendingCount;
                ++m_staleDropped;
                ++m_streamGaps;
            }
            const int slot = (m_pendingHead + m_pendingCount) % capacity;
            m_pending[slot].stamp = stamp;
            std::memcpy(m_pending[slot].probabilities, result,
                        sizeof(float) * NUM_NOTES);
            std::memcpy(m_pending[slot].energies, result + NUM_NOTES,
                        sizeof(float) * NUM_NOTES);
            ++m_pendingCount;
        }
    }

    void NoteInferencer::emitDueResults(int64_t pos)
    {
        while (m_pendingCount > 0)
        {
            PendingResult &pending = m_pending[m_pendingHead];
            const uint64_t age = m_hopsProcessed - pending.stamp;
            // Only the hop that just closed can be age 0 (and only if the
            // worker finished within the same processHop call); a result is
            // never emitted before the window it describes has completed.
            if (age < 1)
                break;

            // A result that missed its scheduled hop still feeds the
            // smoothers and may release notes. applyResult() may still start
            // a note from it while nothing is sounding: under overload the
            // pipeline degrades to late notes instead of going silent, and
            // while a note is held the rule is what keeps a worker stall
            // from cutting and re-triggering it.
            const bool late = age > m_maxAgeHops;
            if (late)
                ++m_late;
            // The confidence pair the crossing is interpolated from is the
            // one of the hop this result describes, so the offset is taken
            // from that hop's end: `age` hops before the end of the hop
            // being processed now. Taking it from the current hop end would
            // stamp every note-on one hop (5.3 ms at 48 kHz/256) late.
            const int64_t onsetBase = onsetBasePosition(pos, age, m_hopFrames);
            applyResult(pending.probabilities, pending.energies, pos, onsetBase, late);

            m_pendingHead = (m_pendingHead + 1) % kPendingCapacity;
            --m_pendingCount;
        }
    }

    void NoteInferencer::applyResult(const float *output_data, const float *energies, int64_t pos,
                                     int64_t onsetBase, bool late)
    {
        if (!m_gain_db || !m_expressivity_db || !m_smoothing || !m_smoothing_offset ||
            !m_onset_threshold || !m_offset_threshold ||
            !m_onset_energy_threshold || !m_offset_energy_threshold)
            return;

        int num_active_notes = 0;
        for (int h = 0; h < NUM_NOTES; h++)
            num_active_notes += m_note_on[h].load(std::memory_order_relaxed);

        // A result that missed its schedule may still start a note while
        // nothing is sounding: a worker that is persistently over budget
        // then degrades to late notes instead of silence. While a note is
        // held, late results only update the state, which is what keeps a
        // worker stall from cutting and re-triggering it.
        const bool allowOnsets = !late || num_active_notes == 0;

        const float gain = powf(10.0f, *m_gain_db * 0.05f);
        const float expressivity = powf(10.0f, *m_expressivity_db * 0.05f);
        const float en_threshold = pow(10, *m_onset_energy_threshold / 20) * gain;
        const float en_threshold_offset = pow(10, *m_offset_energy_threshold / 20) * gain;

        bool triggeron[NUM_NOTES] = {false};
        bool triggeroff[NUM_NOTES] = {false};
        float previous_onset[NUM_NOTES] = {0.0f};
        for (int i = 0; i < NUM_NOTES; i++)
        {
            // The energies travel with the result (computed by the worker
            // from the same analysis window), so the energy gate always
            // matches the probabilities it is applied to.
            const float note_energy = energies[i];

            m_momentary_confidences[i] = output_data[i];
            m_momentary_noteenergies[i] = note_energy;
            previous_onset[i] = smoothed_onsetoutput[i];

            smoothed_onsetoutput[i] = *m_smoothing * smoothed_onsetoutput[i] + (1 - *m_smoothing) * output_data[i]; // simple low pass filter to smooth the output and reduce jitter
            smoothed_offsetoutput[i] = *m_smoothing_offset * smoothed_offsetoutput[i] + (1 - *m_smoothing_offset) * output_data[i];
            if (num_active_notes == 1)
            {
                smoothed_noteenergies[i] = *m_smoothing * smoothed_noteenergies[i] + (1 - *m_smoothing) * note_energy * output_data[i];
                smoothed_offsetnoteenergies[i] = *m_smoothing_offset * smoothed_offsetnoteenergies[i] + (1 - *m_smoothing_offset) * note_energy * output_data[i];
            }
            else
            {
                smoothed_noteenergies[i] = *m_smoothing * smoothed_noteenergies[i] + (1 - *m_smoothing) * note_energy;
                smoothed_offsetnoteenergies[i] = *m_smoothing_offset * smoothed_offsetnoteenergies[i] + (1 - *m_smoothing_offset) * note_energy;
            }

            if (!m_note_on[i].load(std::memory_order_relaxed))
            {
                triggeron[i] = allowOnsets && (smoothed_onsetoutput[i] > *m_onset_threshold && smoothed_noteenergies[i] > en_threshold);
            }
            else
            {
                triggeroff[i] = (smoothed_offsetoutput[i] < *m_offset_threshold && smoothed_offsetnoteenergies[i] < en_threshold_offset);
            }
        }
        if (num_active_notes == 1) // fix for bendings in solos
            for (int i = 0; i < (NUM_NOTES - 1); i++)
            {
                if (smoothed_onsetoutput[i] > smoothed_onsetoutput[i + 1])
                {
                    triggeroff[i + 1] = m_note_on[i + 1].load(std::memory_order_relaxed);
                }
                else
                {
                    triggeroff[i] = m_note_on[i].load(std::memory_order_relaxed);
                }
            }
        for (int i = 0; i < NUM_NOTES; i++)
        {
            if (triggeron[i])
            {
                int velocity = (int)(smoothed_noteenergies[i] / (gain * expressivity) * 127);
                // A note-on with velocity 0 is a note-off: keep it audible.
                velocity = std::clamp(velocity, 1, 127);
                // MPE: allocate a member channel for this note and keep it
                // until the note-off, so the release lands on the same
                // channel even if the mode changes while the note is held.
                const int channel = m_mpeEnabled ? m_mpe.allocate() : 1;
                uint8_t midinote[3] = {static_cast<uint8_t>(0x90 | (channel - 1)),
                                       static_cast<uint8_t>(i + NOTE_OFFSET), static_cast<uint8_t>(velocity)};
                // Place the note where the smoothed confidence crossed the
                // threshold, which is somewhere inside the hop this result
                // describes, not at the current hop end.
                const int64_t eventPos = clampEmit(onsetFramePosition(
                    onsetBase, previous_onset[i], smoothed_onsetoutput[i],
                    *m_onset_threshold, m_hopFrames, m_blockSize));
                if (m_midioutput)
                    m_midioutput->sendMidiMessage(midinote, eventPos);
                m_emittedPitch[i] = i + NOTE_OFFSET;
                m_emittedChannel[i] = channel;
                m_note_on[i].store(true, std::memory_order_relaxed);
                ++m_noteOns;
            }
            if (triggeroff[i] && m_note_on[i])
            {
                releaseNote(i, clampEmit(pos));
            }
        }
    }

    void NoteInferencer::releaseNote(int index, int64_t pos)
    {
        const int channel = m_emittedChannel[index] > 0 ? m_emittedChannel[index] : 1;
        uint8_t midinote[3] = {static_cast<uint8_t>(0x90 | (channel - 1)),
                               static_cast<uint8_t>(m_emittedPitch[index]), 0x00};
        if (m_midioutput)
            m_midioutput->sendMidiMessage(midinote, pos);
        m_note_on[index].store(false, std::memory_order_relaxed);
        // Free the MPE member channel this note held, if any. Done whatever
        // the current mode is, so switching MPE off with notes held cannot
        // leak allocations; the pool ignores the base channel.
        m_mpe.release(channel);
    }

    int64_t NoteInferencer::clampEmit(int64_t position)
    {
        if (position < m_lastEmitPos)
            position = m_lastEmitPos;
        m_lastEmitPos = position;
        return position;
    }

    void NoteInferencer::processHop(int64_t pos, int blockSize)
    {
        m_blockSize = blockSize > 0 ? blockSize : 1;
        const uint64_t stamp = ++m_hopsProcessed;
        // No worker (run() after deactivate, or a failed restart): nothing
        // would drain the queue, and the backpressure waits below would burn
        // their whole budget on every hop of an offline render.
        if (!m_model.running())
            return;
        // The hop's frame was written straight into the queue slot that
        // beginFrame() leased (the filter bank writes its output there), so
        // publishing it hands the hop to the worker without copying 148 KiB.
        // A refused slot is a hole in the stream, handled by the stamp gap in
        // drainResults once inference catches up.
        m_model.publish_frame(stamp);

        drainResults(pos);

        // Render mode (backpressure set): the host is not on a clock, so do
        // not let the audio run further ahead of the results than one hop —
        // exactly the distance a real-time run on a machine that keeps up
        // settles at, so an offline render produces the same timing. Without
        // this the producer would race to fill the queue, the results would
        // all arrive older than the schedule and be discarded, and an offline
        // render would come out silent.
        if (m_backpressureMs > 0 && !m_backpressureBroken && m_hopsProcessed > 1)
        {
            const uint64_t needed = m_hopsProcessed - 1;
            const uint64_t stampBefore = m_lastResultStamp;
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(m_backpressureMs);
            const auto reached = [this, needed]()
            {
                return m_haveLastResultStamp && m_lastResultStamp >= needed;
            };
            // Results may already be in hand; drain, then wait for the worker
            // to make progress rather than spinning a core on it.
            drainResults(pos);
            while (!reached() && offlineWaitPause(deadline))
                drainResults(pos);
            const bool progressed = m_haveLastResultStamp && m_lastResultStamp > stampBefore;
            if (progressed)
                m_backpressureStalls = 0;
            else if (++m_backpressureStalls >= 3)
            {
                // No progress within three whole budgets (a hung worker, or
                // an interpreter that keeps failing): waiting again on every
                // hop would stretch the render to a fraction of real time -
                // 187.5 hops/s at 200 ms each is 37.5 s per second of
                // audio. A single slow budget must not trigger this (the
                // first invoke after a fresh interpreter warms XNNPack up),
                // so it takes three consecutive stalls. Fall back to the
                // drop policy for the rest of the render;
                // setBackpressureMs() re-arms the escape.
                m_backpressureBroken = true;
                // Also disarm the producer's wait for queue room: a worker
                // this slow fills the input queue, and waiting for room on
                // every hop would burn the same budget again.
                m_model.setBackpressureMs(0);
                m_logger.error("Inference made no progress within three back-pressure "
                               "budgets; falling back to the drop policy for the rest "
                               "of this render\n");
            }
        }

        emitDueResults(pos);
    }

    void NoteInferencer::getDebugData(float *smoothed_confidences, float *smoothed_energies,
                                      float *momentary_confidences, float *momentary_energies,
                                      bool *note_on, float *smoothed_offset_confidences,
                                      float *smoothed_offset_energies) const
    {
        for (int i = 0; i < NUM_NOTES; ++i)
        {
            smoothed_confidences[i] = smoothed_onsetoutput[i];
            smoothed_energies[i] = smoothed_noteenergies[i];
            if (smoothed_offset_confidences != nullptr)
                smoothed_offset_confidences[i] = smoothed_offsetoutput[i];
            if (smoothed_offset_energies != nullptr)
                smoothed_offset_energies[i] = smoothed_offsetnoteenergies[i];
            momentary_confidences[i] = m_momentary_confidences[i];
            momentary_energies[i] = m_momentary_noteenergies[i];
            if (note_on != nullptr)
                note_on[i] = m_note_on[i].load(std::memory_order_relaxed);
        }
    }

    NoteInferenceStats NoteInferencer::getStats() const
    {
        NoteInferenceStats stats;
        stats.hopsProcessed = m_hopsProcessed;
        stats.inputDropped = m_model.inputDropped();
        stats.outputDropped = m_model.outputDropped();
        stats.streamGaps = m_streamGaps;
        stats.staleDropped = m_staleDropped;
        stats.late = m_late;
        stats.flushes = m_flushes;
        stats.invokeFailures = m_model.invokeFailures();
        stats.noteOns = m_noteOns;
        stats.meanInferenceMs = m_model.meanInferenceMs();
        stats.maxInferenceMs = m_model.maxInferenceMs();
        return stats;
    }

} // namespace GuitarMidi
