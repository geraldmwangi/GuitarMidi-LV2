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
#pragma once
#include <time.h>
#include <guitarmidi/filterbank.hpp>
#include <guitarmidi/fretboardrepresentation.hpp>
#include <memory>
#include <vector>
#include <map>
#include <guitarmidi/noteinferencer.hpp>
#include <guitarmidi/config.hpp>
#include <zita-resampler/resampler.h>
#include <guitarmidi/fretboard_api.hpp>

using namespace std;
using namespace GuitarMidi;
/**
 * @brief FretBoard holds a filterbank and a noteinferencer. It is responsible for setting up the filterbank based on the fretboard representation and processing the audio input
 * in polyphonic audio. The parameters of the noteinferencer are: smoothing, smoothing offset, onset threshold, offset threshold, onset energy threshold and offset energy threshold. The gain of the filters in the filterbank can also be controlled from the host.
 *  The audio output of the filters in the filterbank can be sent to the host for visualization or debugging purposes. 
 * The note select and harmonic select controls can be used to select which notes and harmonics are active in the filterbank output for visualization or debugging purposes.
 * When the samplerate of the host is different from the native samplerate of the plugin, the audio input is resampled to the native samplerate before being processed by the filterbank and noteinferencer. 
 * The resampled audio is stored in a separate buffer and processed by the plugin. 
 * 
 */
class FretBoard:public FretBoardAPI
{
private:
   

    /* The instance's log sink (see logging.hpp); the inferencer logs through
     * a copy of it. Declared first so it outlives everything that logs. */
    const Logger m_logger;

    GuitarMidi::FretBoardRepresentation m_fretboard_rep;

    FilterBank m_filterbank;
#ifdef WITH_AUDIO_OUTPUT
    NoteAudioFilterBank m_note_audio_filterbank;
#endif
    NoteInferencer m_noteinferencer;
    int m_samplerate=48000;
    Resampler m_resampler;
    float* m_input_buffer=nullptr;
    int m_resample_buffer_size=0;
    float* m_resampled_buffer=nullptr;
    /** Samples accumulated towards the next BUFFER_SIZE analysis hop. */
    int m_hopFill=0;
    /** Whether this thread already had flush-to-zero enabled (see
     * denormals.hpp); set on the first process() call, i.e. on the audio
     * thread rather than on whatever thread activate() ran on. */
    bool m_flushToZero = false;
    /** Host block size of the current process() call, for event clamping. */
    int m_blockSize=0;
    /** Largest host block size observed; the scheduling bound grows with it. */
    int m_hostBufferSize=BUFFER_SIZE;

    /** Processes an audio block after sample-rate conversion. */
    void process_resampled(int nsamples,int pos=0);
    /** Processes an audio block at the native sample rate. */
    void process_direct(int nsamples,int pos=0);
    /** Leases the inference queue slot an analysis hop's output is written
     * into (or clears it when the hop's frame is refused). */
    void beginFrame();
#ifdef WITH_AUDIO_OUTPUT
    /** Updates per-note audio routing from the currently held notes. */
    void updateNoteAudioRouting();
#endif
    bool initializeFilterbank(int samplerate, int buffer_size);
    /** Feeds resampled samples to the filter bank in hop-sized chunks.
     * `hostPos` is the offset of the input chunk in the host block, used by
     * the filter-output write (audio-output build only). */
    void consumeResampled(const float* data,int count,int eventPos=0,int hostPos=0);

public:
    /**
     * @brief Construct a new Fret Board object. Setup the bank of NoteClassifiers at the standard E A D g b e tuning of the guitar up to the 5th fret

     */
    explicit FretBoard(GuitarMidiOutput*, const Logger *logger = nullptr);
    /** Releases resampling buffers and fretboard resources. */
    virtual ~FretBoard(){

        if(m_resampled_buffer){
            delete[] m_resampled_buffer;
        }
    };


    /**
     * @brief Set the Audio Input buffer
     * 
     * @param input 
     */
    virtual void setAudioInput(const float *input);





    /** Returns the MIDI output used by note inference. */
    GuitarMidiOutput* getMidiOutput(){
        return m_noteinferencer.getMidiOutput();
    }



    /** Sets the smoothing control. */
    virtual void setSmoothing(float* smoothing){
        m_noteinferencer.setSmoothing(smoothing);
    }

    /** Sets the note-on threshold control. */
    virtual void setOnsetThreshold(float* threshold){
        m_noteinferencer.setOnsetThreshold(threshold);
    }

    /** Sets the note-off threshold control. */
    virtual void setOffsetThreshold(float* threshold){
        m_noteinferencer.setOffsetThreshold(threshold);
    }

    /** Sets the smoothing time used for note-off detection. */
    virtual void setSmoothingOffset(float* smoothing_offset){
        m_noteinferencer.setSmoothingOffset(smoothing_offset);
    } 

    /** Sets the note-on energy threshold control. */
    virtual void setOnsetEnergyThreshold(float* threshold){
        m_noteinferencer.setOnsetEnergyThreshold(threshold);
    }
    /** Sets the note-off energy threshold control. */
    virtual void setOffsetEnergyThreshold(float* threshold){
        m_noteinferencer.setOffsetEnergyThreshold(threshold);
    }  
    /** Sets the filter and inference gain control. */
    virtual void setGain(float* gain_db){
        m_filterbank.setGain(gain_db);
#ifdef WITH_AUDIO_OUTPUT
        m_note_audio_filterbank.setGain(gain_db);
#endif
        m_noteinferencer.setGain(gain_db);
    }
    /** Sets the MIDI expressivity control. */
    virtual void setExpressivity(float* expressivity_db){
        m_noteinferencer.setExpressivity(expressivity_db);
    }
#ifdef WITH_AUDIO_OUTPUT
    /** Sets the optional audio output buffer. */
    virtual void setAudioOutputBuffer(float *output)
    {
        m_noteinferencer.setAudioOutputBuffer(output);
    }

    virtual void setNoteAudioOutputBuffer(int slot, float *output)
    {
        m_note_audio_filterbank.setNoteAudioOutputBuffer(slot, output);
    }

    /** Sets the optional filter output buffer. */
    virtual void setFilterOutputBuffer(float *output)
    {
        m_filterbank.setAudioOutputBuffer(output);
    }
    /** Sets the optional note-selection control buffer. */
    virtual void setNoteSelectControl(float* note_select_buffer){
        m_filterbank.setNoteSelectControl(note_select_buffer);
    }
    /** Sets the optional harmonic-selection control buffer. */
    virtual void setHarmonicSelectControl(float* harmonic_select_buffer){
        m_filterbank.setHarmonicSelectControl(harmonic_select_buffer);
    }
#endif

    /**
     * @brief initialize the filterbank
     * 
     */
    virtual bool initialize(const std::string& bundle_path,int samplerate,int buffer_size);
    bool initializeFromBuffer(const char* model_data, std::size_t model_size, int samplerate, int buffer_size) override;

    /**
     * @brief finalize all filters and release allocated resources
     *
     */
    virtual void finalize();

    /**
     * Restarts the inference worker after finalize() (an LV2
     * deactivate/activate cycle: hosts deactivate and re-activate instances
     * around buffer-size changes and graph edits). Returns false if the
     * model could not be reloaded.
     */
    virtual bool reactivate();

    /**
     * @brief process audio with the filterbank and noteinferencer. The audio is processed in blocks of the size of the host buffer size. 
     * If the samplerate of the host is different from the native samplerate of the plugin, the audio is resampled before being processed by the filterbank and noteinferencer. 
     * The output of the noteinferencer is sent to the midi output buffer as MIDI messages. 
     * 
     * @param nsamples 
     */
    virtual void process(int nsamples);

    /** Pipeline hand-off bound in host frames (analysis window plus the
     * scheduling bound), converted from the native analysis rate. A
     * diagnostic figure, not host-compensable latency: see
     * docs/inference-timing.md. */
    virtual uint32_t getLatencyFrames() const
    {
        // The pipeline analyses at the native rate; scale the bound into
        // host frames so the figure is on the host's timeline (706 frames
        // at 44.1 kHz, 1536 at 96 kHz, for 256-sample blocks).
        return GuitarMidi::nativeToHostFrames(m_noteinferencer.latencyFrames(),
                                              m_samplerate);
    }

    /** Pipeline counters and inference timings. */
    virtual NoteInferenceStats getInferenceStats() const
    {
        return m_noteinferencer.getStats();
    }

    /**
     * Testing/diagnostics hook: lower bound for one inference invocation in
     * milliseconds. 0 disables the delay. Used by the pipeline tests to
     * simulate a machine that cannot keep up with real time.
     */
    void setInferenceDelayMs(int delay_ms)
    {
        m_noteinferencer.setInferenceDelayMs(delay_ms);
    }

    /**
     * Opt-in producer wait when the inference queue is full. 0 keeps the
     * real-time policy (drop and report); a positive value is for offline
     * rendering, where waiting keeps every note.
     */
    virtual void setBackpressureMs(int milliseconds)
    {
        m_noteinferencer.setBackpressureMs(milliseconds);
    }

    /** Copies the latest smoothed and momentary note debug values. */
    virtual void getNoteDebugData(float *smoothed_confidences, float *smoothed_energies,
                                  float *momentary_confidences, float *momentary_energies,
                                  bool *note_on = nullptr,
                                  float *smoothed_offset_confidences = nullptr,
                                  float *smoothed_offset_energies = nullptr) const
    {
        m_noteinferencer.getDebugData(smoothed_confidences, smoothed_energies,
                                      momentary_confidences, momentary_energies, note_on,
                                      smoothed_offset_confidences, smoothed_offset_energies);
    }

    /** Copies decimated signed waveform samples for every filter. */
    virtual void getFilterWaveforms(float *waveforms, uint32_t samples_per_filter) const;
};


