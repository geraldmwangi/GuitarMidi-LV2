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
#include <guitarmidi/fretboard.hpp>
#include <guitarmidi/denormals.hpp>
#include <algorithm>

using namespace GuitarMidi;

FretBoardAPI* creatFretBoard(GuitarMidiOutput* midioutput, const Logger *logger){
    return new FretBoard(midioutput, logger);
}
FretBoard::FretBoard(GuitarMidiOutput* midioutput, const Logger *logger)
    : m_logger(logger != nullptr ? *logger : Logger()),
      m_noteinferencer(midioutput, &m_logger)
{
}

void FretBoard::setAudioInput(const float *input)
{
    if (m_samplerate != NATIVE_SAMPLERATE)
    {
        m_input_buffer = const_cast<float *>(input);
        m_filterbank.setInput(m_resampled_buffer);
#ifdef WITH_AUDIO_OUTPUT
        m_note_audio_filterbank.setInput(m_resampled_buffer);
#endif
    }
    else
    {
        m_filterbank.setInput(input);
#ifdef WITH_AUDIO_OUTPUT
        m_note_audio_filterbank.setInput(input);
#endif
    }
}


bool FretBoard::initialize(const std::string &bundle_path, int samplerate, int buffer_size)
{
    // Stop a worker from a previous session first: the schedule is then set
    // exactly (not grown) for this session's block size, and the queues can
    // be resized.
    m_noteinferencer.finalize();
    if (!initializeFilterbank(samplerate, buffer_size))
        return false;
    return m_noteinferencer.initialize(bundle_path);
}

bool FretBoard::initializeFromBuffer(const char* model_data, std::size_t model_size, int samplerate, int buffer_size)
{
    m_noteinferencer.finalize();
    if (!initializeFilterbank(samplerate, buffer_size))
        return false;
    return m_noteinferencer.initializeFromBuffer(model_data, model_size);
}

bool FretBoard::initializeFilterbank(int samplerate, int buffer_size)
{
    m_logger.info("Initializing FretBoard with samplerate %d and buffer size %d ", samplerate, buffer_size);
    // Re-initialization must not leak the previous resampling buffer or
    // carry over a half-filled hop: initialize() is public API and a live
    // board can be re-initialized.
    delete[] m_resampled_buffer;
    m_resampled_buffer = nullptr;
    m_hopFill = 0;
    // check if the samplerate of the host is different from the native samplerate of the plugin, if so, setup the resampler
    if (samplerate != NATIVE_SAMPLERATE)
    {
        m_logger.info("Host samplerate  %d is different from plugin samplerate %d, resampling will be performed", samplerate, NATIVE_SAMPLERATE);
        m_resample_buffer_size = buffer_size;
        m_resampled_buffer = new float[m_resample_buffer_size];
        if (m_resampler.setup(samplerate, NATIVE_SAMPLERATE, 1, 16))
        {
            m_logger.error("Failed to setup resampler");
            return false;
        }
        // Prefill with inpsize()/2 - 1 zeroes, which is what makes the first
        // output sample correspond to the first input sample (see the
        // zita-resampler manual, "inpdist"). Priming with inpsize() - 1, as
        // this used to, adds half a filter of delay: about 0.34 ms at every
        // non-48 kHz rate, measured by tests/test_resampler_latency.cpp.
        m_resampler.inp_count = m_resampler.inpsize() / 2 - 1;
        m_resampler.inp_data = 0;
        m_resampler.out_count = 999999;
        m_resampler.out_data = 0;
        m_resampler.process();

        // Set the initial conditions, input buffer empty.
        m_resampler.out_data = m_resampled_buffer;
        m_resampler.out_count = buffer_size;
    }

    // setup the filterbank with the filter representations from the fretboard representation
    m_samplerate = samplerate;
    // The scheduling bound is derived from the blocks the host actually
    // runs: initializeFilterbank sets it from this block size, and process()
    // grows it the first time a larger block is seen. It deliberately does
    // not use a host-announced maximum, which may never be exercised.
    m_hostBufferSize = buffer_size;
    m_noteinferencer.setHostBufferSize(buffer_size);
    // One hop in host frames, for the sub-hop onset placement: the analysis
    // window is BUFFER_SIZE frames of the 48 kHz domain, which is fewer host
    // frames at 44.1 kHz and more at 96 kHz.
    m_noteinferencer.setHopFrames(
        static_cast<int>(nativeToHostFrames(BUFFER_SIZE, samplerate)));
    m_fretboard_rep = FretBoardRepresentation();
    const auto filter_representations = m_fretboard_rep.get_filterrepresentations();
    m_filterbank.setup(filter_representations, NATIVE_SAMPLERATE, buffer_size);
#ifdef WITH_AUDIO_OUTPUT
    m_note_audio_filterbank.setup(
        filter_representations, NATIVE_SAMPLERATE, buffer_size);
#endif
    return true;
}

void FretBoard::finalize()
{
    m_noteinferencer.finalize();

    m_filterbank.reset();
#ifdef WITH_AUDIO_OUTPUT
    m_note_audio_filterbank.reset();
#endif
    m_hopFill = 0;
}

bool FretBoard::reactivate()
{
    // The filter bank state was reset by finalize(); the worker restart
    // also starts detection from a clean slate, so a deactivate/activate
    // cycle behaves like the start of a session.
    return m_noteinferencer.reactivate();
}

void FretBoard::process(int nsamples)
{
    if (!m_flushToZero)
    {
        // The filter bank's decaying biquad tails would otherwise cost the
        // subnormal penalty (see denormals.hpp). One check per block, and it
        // runs on the thread that actually does the DSP.
        enableFlushToZero();
        m_flushToZero = true;
    }
    // prepare the output stream
    m_noteinferencer.preprocess();
    m_blockSize = nsamples;
#ifdef WITH_AUDIO_OUTPUT
    m_filterbank.setHostBufferSize(nsamples);
    m_note_audio_filterbank.setHostBufferSize(nsamples);
#endif
    // A block larger than every one seen before grows the scheduling bound
    // now (the queues follow at the next worker restart). The bound is
    // derived from what the host actually runs, never from an announced
    // maximum: a host that reserves 8192 frames for offline export and then
    // runs 256-frame blocks must not get an 8192-frame schedule.
    if (nsamples > m_hostBufferSize)
    {
        m_hostBufferSize = nsamples;
        m_noteinferencer.setHostBufferSize(nsamples);
    }

    // Drive the filter bank in chunks that end exactly on an analysis hop.
    // That keeps the rolling filter buffer aligned (the model is never handed
    // a rotated window) and gives every hop a real position in the block.
    int done = 0;
    while (done < nsamples)
    {
        if (m_samplerate != NATIVE_SAMPLERATE)
        {
            int n = nsamples - done;
            const int budget = m_resampler.inpsize() - 1;
            if (budget > 0 && n > budget)
                n = budget;
            process_resampled(n, done);
            done += n;
        }
        else
        {
            const int n = std::min(nsamples - done, BUFFER_SIZE - m_hopFill);
            process_direct(n, done);
            done += n;
        }
    }

    m_noteinferencer.postprocess();
}

void FretBoard::process_resampled(int nsamples,int pos)
{
    m_resampler.inp_data = m_input_buffer + pos;
    m_resampler.inp_count = nsamples;
    while (m_resampler.inp_count > 0)
    {
        m_resampler.out_data = m_resampled_buffer;
        m_resampler.out_count = m_resample_buffer_size;
        const int before_in = m_resampler.inp_count;
        m_resampler.process();
        const int produced = m_resample_buffer_size - m_resampler.out_count;
        const int consumed = before_in - m_resampler.inp_count;
        if (produced > 0)
        {
            // The hop completed somewhere inside this input chunk; place its
            // events there instead of at the block boundary.
            const int eventPos = pos + std::min(nsamples - 1, consumed);
            consumeResampled(m_resampled_buffer, produced, eventPos, pos);
        }
        if (consumed == 0 && produced == 0)
            break; // the resampler made no progress; do not spin
    }
}

void FretBoard::consumeResampled(const float* data,int count,int eventPos,int hostPos)
{
    int off = 0;
    while (off < count)
    {
        const int n = std::min(count - off, BUFFER_SIZE - m_hopFill);
        if (m_hopFill == 0)
            beginFrame(); // this chunk starts a hop
        // The filter output is indexed in host-block frames: resampled
        // frame j is j * m_samplerate / NATIVE_SAMPLERATE host frames into
        // the chunk that started at hostPos. Clamped to the block, so the
        // visualization can never write past the port buffer.
        const int64_t outPos = std::min<int64_t>(
            m_blockSize - 1,
            hostPos + (static_cast<int64_t>(off) * m_samplerate) / NATIVE_SAMPLERATE);
        m_filterbank.process(n, off, static_cast<int>(outPos));
#ifdef WITH_AUDIO_OUTPUT
        m_note_audio_filterbank.process(n, off, static_cast<int>(outPos));
#endif
        off += n;
        m_hopFill += n;
        if (m_hopFill == BUFFER_SIZE)
        {
            m_hopFill = 0;
            m_noteinferencer.processHop(
                std::min<int64_t>(m_blockSize - 1, eventPos), m_blockSize);
        }
    }
}

void FretBoard::beginFrame()
{
#ifdef WITH_AUDIO_OUTPUT
    updateNoteAudioRouting();
#endif
    // The filter bank writes the hop's output straight into the queue slot
    // the worker will read (nullptr: no room, the hop is dropped and the
    // output goes to the filter bank's internal buffer).
    m_filterbank.setOutputFrame(m_noteinferencer.beginFrame());
}

#ifdef WITH_AUDIO_OUTPUT
void FretBoard::updateNoteAudioRouting()
{
    int notes[NUM_NOTE_AUDIO_OUTPUTS];
    for (int &note : notes)
        note = -1;
    m_noteinferencer.getActiveNoteIndices(notes, NUM_NOTE_AUDIO_OUTPUTS);
    m_note_audio_filterbank.setNoteAudioNotes(notes);
}
#endif

void FretBoard::process_direct(int nsamples,int pos)
{
    if (m_hopFill == 0)
        beginFrame(); // this chunk starts a hop
    m_filterbank.process(nsamples,pos);
#ifdef WITH_AUDIO_OUTPUT
    m_note_audio_filterbank.process(nsamples,pos);
#endif
    m_hopFill += nsamples;
    if (m_hopFill >= BUFFER_SIZE)
    {
        m_hopFill = 0;
        // pos + nsamples is the first sample after the analysed window; clamp
        // to the block because an LV2 event time must be inside it.
        m_noteinferencer.processHop(
            std::min<int64_t>(m_blockSize - 1, pos + nsamples), m_blockSize);
    }
}

void FretBoard::getFilterWaveforms(float *waveforms, uint32_t samples_per_filter) const
{
    if (samples_per_filter == 0)
        return;

    const AudioBuffer2D filter_buffer = m_filterbank.get_waveform_buffer();
    for (int filter = 0; filter < NUM_FILTERS; ++filter)
    {
        const float *samples = filter_buffer.audio_buffer_2D + filter * filter_buffer.window_size;
        for (uint32_t point = 0; point < samples_per_filter; ++point)
        {
            const uint32_t sample = point * filter_buffer.window_size / samples_per_filter;
            waveforms[filter * samples_per_filter + point] = samples[sample];
        }
    }
}
