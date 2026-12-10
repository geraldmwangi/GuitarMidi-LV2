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
#include <vector>
#include <map>
#include <memory>
#include <guitarmidi/config.hpp>
#include <guitarmidi/common.hpp>
using namespace std;
#define NUM_FILTERS     (NUM_NOTES * NUM_HARMONICS)
#define NUM_SECTIONS    2      // = N (LP prototype order). BP order = 2*N = 4.
namespace GuitarMidi{

    /**
    * The FilterBank class manages a collection of Filter objects and is set up based on a provided map of filter representations.
    * It contains one 2D audio buffer that holds the output of all the filters in the bank in which each row corresponds to the output of a single filter.
    * This buffer is then used in noteinferencer to infer the played notes based on the output of the filters in the filter bank.
    *  * Difference equation direct form II implementation of the filters in the filter bank:
 * d1[n]=v[n-1]
 * d2[n]=v[n-2]
 *  v[n] =         x[n] - (a1/a0)*d1[n] - (a2/a0)*d2[n]
 *  y(n) = (b0/a0)*v[n] + (b1/a0)*d1[n] + (b2/a0)*d2[n]
    */
    class FilterBank{

        private:
           
            AudioBuffer2D m_filterbankbuffer; //number of filters x buffersize
            AudioBuffer2D m_filterwaveformbuffer;
            // Contiguous copy of the rolling filter output, oldest sample first.
            // The model must never be handed a wrapped buffer: for host block
            // sizes that do not divide BUFFER_SIZE the raw buffer is rotated,
            // which puts a discontinuity in the middle of the analysis window.
            AudioBuffer2D m_framebuffer;
            //filter coefficients for the filters in the filter bank for direct form II implementation
            // Section-major, filter-minor: one section's coefficients for four
            // filters are contiguous, so the kernel reads them as one vector
            // and keeps them in registers for a whole hop. A group of four
            // filters is one note's harmonics (filter id = note *
            // NUM_HARMONICS + harmonic), which is also what the audio-output
            // selection needs.
            alignas(16) float m_b0[NUM_SECTIONS][NUM_FILTERS];
            alignas(16) float m_b1[NUM_SECTIONS][NUM_FILTERS];
            alignas(16) float m_b2[NUM_SECTIONS][NUM_FILTERS];
            alignas(16) float m_a1[NUM_SECTIONS][NUM_FILTERS];
            alignas(16) float m_a2[NUM_SECTIONS][NUM_FILTERS];

            // Direct Form II state: two input history, two output history per
            // section, same layout as the coefficients.
            alignas(16) float m_s1[NUM_SECTIONS][NUM_FILTERS];
            alignas(16) float m_s2[NUM_SECTIONS][NUM_FILTERS];
            // Waveform-visualization capture column for every sample of the
            // chunk being processed (-1 = no capture): the bookkeeping moved
            // out of the per-filter loop, so it is computed once per chunk.
            int16_t m_capture_column[BUFFER_SIZE];
            // External target for a hop's output (see setOutputFrame()).
            float *m_output_frame = nullptr;
            float *m_input;
            float *m_gain_db;
            int m_hostbuffer_size;
            int m_current_buffer_offset;
            uint32_t m_waveform_sample_phase = 0;
            uint32_t m_waveform_capture_column = 0;
            static constexpr uint32_t WAVEFORM_CAPTURE_INTERVAL = NATIVE_SAMPLERATE / 20;
            #ifdef WITH_AUDIO_OUTPUT
            // Optional ports: a host (or a test) may leave them at NULL, and
            // the write is clamped to the host block announced at setup so a
            // misbehaving host cannot corrupt memory.
            float *m_filter_output_buffer = nullptr;
            float *m_note_select = nullptr;
            float *m_harmonic_select = nullptr;
            float *m_note_audio_outputs[NUM_NOTE_AUDIO_OUTPUTS] = {};
            int m_note_audio_notes[NUM_NOTE_AUDIO_OUTPUTS] =
                {-1, -1, -1, -1, -1, -1};
            #endif
            public:
            static constexpr uint32_t WAVEFORM_SAMPLES = 64;

            /** Allocates and initializes the filter-bank output buffer. */
            FilterBank(){
                // Allocate the 2D audio buffer (num_filters x window_size)
                m_filterbankbuffer.num_filters = NUM_FILTERS;
                m_filterbankbuffer.window_size = BUFFER_SIZE;
                m_filterbankbuffer.audio_buffer_2D = new float[NUM_FILTERS * m_filterbankbuffer.window_size];
                m_filterwaveformbuffer.num_filters = NUM_FILTERS;
                m_filterwaveformbuffer.window_size = WAVEFORM_SAMPLES;
                m_filterwaveformbuffer.audio_buffer_2D = new float[NUM_FILTERS * m_filterwaveformbuffer.window_size];
                m_framebuffer.num_filters = NUM_FILTERS;
                m_framebuffer.window_size = BUFFER_SIZE;
                m_framebuffer.audio_buffer_2D = new float[NUM_FILTERS * m_framebuffer.window_size]();
                m_current_buffer_offset = 0;
            };
            /** Releases the filter-bank output buffer. */
            ~FilterBank(){
                // Free the 2D audio buffer
                delete[] m_filterbankbuffer.audio_buffer_2D;
                delete[] m_filterwaveformbuffer.audio_buffer_2D;
                delete[] m_framebuffer.audio_buffer_2D;
            };

            /** Configures filter coefficients for the requested fretboard representation. */
            void setup(map<unsigned int,FilterRepresentation> filterreps,int samplerate,int hostbuffer_size);
            /** Sets the filter-bank gain control. */
            void setGain(float* gain_db){
                m_gain_db = gain_db;
            }
            /** Sets the audio input buffer to process. */
            void setInput(const float *input)
            {
                m_input = const_cast<float *>(input);
                // for(auto f:m_filters){
                //     f.second->setInput(input);
                // }
                
            }

            /**
             * Processes a block of audio through all filters. `pos` is the
             * offset of the chunk in the input buffer; `output_pos`
             * (audio-output build only) is its offset in the host block,
             * which differs from `pos` on the resampled path — -1 uses
             * `pos`. The filter-output write is clamped to the host block
             * size announced at setup.
             */
            void process(int nsamples,int pos=0,int output_pos=-1);

            /**
             * Where the samples of the next analysis hop are written:
             * NUM_FILTERS rows of BUFFER_SIZE floats, oldest first. The filter
             * bank writes its output there directly instead of into its own
             * rolling buffer, which is how a hop reaches the inference queue
             * without being copied; FretBoard sets this per hop from
             * NoteInferencer::beginFrame(), and nullptr (the default, and the
             * path captureFrame() reads) means the internal buffer.
             */
            void setOutputFrame(float *frame)
            {
                m_output_frame = frame;
            }

            /** Returns the filter-bank output buffer. */
            AudioBuffer2D get_buffer() const{
                return m_filterbankbuffer;
            }

            /**
             * Copies the most recent BUFFER_SIZE output samples of every
             * filter into a contiguous, oldest-first frame.
             */
            void captureFrame();

            /**
             * Returns the most recent BUFFER_SIZE output samples of every
             * filter as a contiguous, oldest-first frame.
             *
             * With an external output frame (setOutputFrame(), the running
             * plugin) that frame *is* the window and nothing is copied. With
             * the internal rolling buffer, an aligned buffer (the caller feeds
             * hop-aligned chunks, which FretBoard always does) is returned as
             * is and anything else is linearised by captureFrame().
             */
            const float *analysisFrame()
            {
                if (m_output_frame != nullptr)
                    return m_output_frame;
                if (m_current_buffer_offset % BUFFER_SIZE == 0)
                    return m_filterbankbuffer.audio_buffer_2D;
                captureFrame();
                return m_framebuffer.audio_buffer_2D;
            }

            /** Returns the contiguous frame filled by captureFrame(). */
            AudioBuffer2D get_frame_buffer() const{
                return m_framebuffer;
            }

            /** Returns the signed filter responses used for waveform visualization. */
            AudioBuffer2D get_waveform_buffer() const{
                return m_filterwaveformbuffer;
            }

            /** Resets filter state and processing offsets. */
            void reset();
#ifdef WITH_AUDIO_OUTPUT
            /** Sets the optional filter output buffer. */
            void setAudioOutputBuffer(float *output)
            {
                m_filter_output_buffer = output;
            }
            /** Sets an optional per-note audio output buffer. */
            void setNoteAudioOutputBuffer(int slot, float *output)
            {
                if (slot >= 0 && slot < NUM_NOTE_AUDIO_OUTPUTS)
                    m_note_audio_outputs[slot] = output;
            }
            /** Sets active note indices in output-slot order. */
            void setNoteAudioNotes(const int *notes)
            {
                for (int slot = 0; slot < NUM_NOTE_AUDIO_OUTPUTS; ++slot)
                    m_note_audio_notes[slot] = notes != nullptr ? notes[slot] : -1;
            }
            /** Updates the current host block size for bounded output writes. */
            void setHostBufferSize(int size)
            {
                m_hostbuffer_size = size > 0 ? size : 0;
            }
            /** Sets the optional note-selection control buffer. */
            void setNoteSelectControl(float* note_select_buffer){
                m_note_select = note_select_buffer;
            }
            /** Sets the optional harmonic-selection control buffer. */
            void setHarmonicSelectControl(float* harmonic_select_buffer){
                m_harmonic_select = harmonic_select_buffer;
            }
#endif


    };
}
