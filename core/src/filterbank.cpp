// filterbank.cpp
#include <guitarmidi/filterbank.hpp>
#include <guitarmidi/butterworth.hpp>
#include <guitarmidi/simd4.hpp>
#include <algorithm>
#include <complex>
#include <cmath>
#include <cstring>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
using namespace GuitarMidi;

namespace
{
    /**
     * One Transposed Direct Form II biquad section, four filters at a time.
     * The operation order is the scalar kernel's:
     *   y  = b0 * x + s1
     *   s1 = b1 * x - a1 * y + s2
     *   s2 = b2 * x - a2 * y
     * so the vector path reproduces the scalar results (no FMA contraction is
     * requested; see simd4.hpp).
     */
    inline simd4::v4 biquad_section(simd4::v4 x, simd4::v4 b0, simd4::v4 b1, simd4::v4 b2,
                                    simd4::v4 a1, simd4::v4 a2, simd4::v4 &s1, simd4::v4 &s2)
    {
        const simd4::v4 y = simd4::add(simd4::mul(b0, x), s1);
        s1 = simd4::add(simd4::sub(simd4::mul(b1, x), simd4::mul(a1, y)), s2);
        s2 = simd4::sub(simd4::mul(b2, x), simd4::mul(a2, y));
        return y;
    }
} // namespace

template <int HarmonicsPerNote, int FilterQ, bool NoteAudioOutputs>
FilterBankT<HarmonicsPerNote, FilterQ, NoteAudioOutputs>::FilterBankT()
{
    if constexpr (!NoteAudioOutputs)
    {
        m_filterbankbuffer.num_filters = FILTER_COUNT;
        m_filterbankbuffer.window_size = BUFFER_SIZE;
        m_filterbankbuffer.audio_buffer_2D =
            new float[FILTER_COUNT * BUFFER_SIZE];
        m_filterwaveformbuffer.num_filters = FILTER_COUNT;
        m_filterwaveformbuffer.window_size = WAVEFORM_SAMPLES;
        m_filterwaveformbuffer.audio_buffer_2D =
            new float[FILTER_COUNT * WAVEFORM_SAMPLES];
        m_framebuffer.num_filters = FILTER_COUNT;
        m_framebuffer.window_size = BUFFER_SIZE;
        m_framebuffer.audio_buffer_2D =
            new float[FILTER_COUNT * BUFFER_SIZE]();
    }
}

template <int HarmonicsPerNote, int FilterQ, bool NoteAudioOutputs>
FilterBankT<HarmonicsPerNote, FilterQ, NoteAudioOutputs>::~FilterBankT()
{
    delete[] m_filterbankbuffer.audio_buffer_2D;
    delete[] m_filterwaveformbuffer.audio_buffer_2D;
    delete[] m_framebuffer.audio_buffer_2D;
}

template <int HarmonicsPerNote, int FilterQ, bool NoteAudioOutputs>
void FilterBankT<HarmonicsPerNote, FilterQ, NoteAudioOutputs>::setup(
    std::map<unsigned, FilterRepresentation> filterreps,
    int samplerate, int hostbuffer_size)
{
    m_hostbuffer_size = hostbuffer_size;

    for (auto &kv : filterreps)
    {
        const int source_fid = kv.second.filter_id;
        const double fc = kv.second.center_freq;
        const int note = source_fid / NUM_HARMONICS;
        const int harmonic = source_fid % NUM_HARMONICS;
        const int fid = note * HarmonicsPerNote + harmonic;
        const double bw = fc / FilterQ;

        // The design works per filter; the coefficient arrays are
        // section-major, so scatter the two sections into them.
        float b0[NUM_SECTIONS], b1[NUM_SECTIONS], b2[NUM_SECTIONS];
        float a1[NUM_SECTIONS], a2[NUM_SECTIONS];
        design_butterworth_bandpass_N2(fc, bw, (double)samplerate,
                                       b0, b1, b2, a1, a2);
        for (int s = 0; s < NUM_SECTIONS; ++s)
        {
            m_b0[s][fid] = b0[s];
            m_b1[s][fid] = b1[s];
            m_b2[s][fid] = b2[s];
            m_a1[s][fid] = a1[s];
            m_a2[s][fid] = a2[s];
        }

        if constexpr (HarmonicsPerNote > NUM_HARMONICS)
        {
            if (harmonic == 0)
            {
                for (int h = NUM_HARMONICS; h < HarmonicsPerNote; ++h)
                {
                    const double overtone_fc = fc * (h + 1);
                    const double overtone_bw = overtone_fc / FilterQ;
                    float overtone_b0[NUM_SECTIONS], overtone_b1[NUM_SECTIONS];
                    float overtone_b2[NUM_SECTIONS], overtone_a1[NUM_SECTIONS];
                    float overtone_a2[NUM_SECTIONS];
                    design_butterworth_bandpass_N2(
                        overtone_fc, overtone_bw, static_cast<double>(samplerate),
                        overtone_b0, overtone_b1, overtone_b2,
                        overtone_a1, overtone_a2);
                    const int overtone_id = note * HarmonicsPerNote + h;
                    for (int s = 0; s < NUM_SECTIONS; ++s)
                    {
                        m_b0[s][overtone_id] = overtone_b0[s];
                        m_b1[s][overtone_id] = overtone_b1[s];
                        m_b2[s][overtone_id] = overtone_b2[s];
                        m_a1[s][overtone_id] = overtone_a1[s];
                        m_a2[s][overtone_id] = overtone_a2[s];
                    }
                }
            }
        }
    }

#ifdef WITH_AUDIO_OUTPUT
    if constexpr (NoteAudioOutputs)
    {
        // Normalize the rising half of a Hamming window so its endpoints are
        // exactly zero and one for click-free note transitions.
        for (int i = 0; i < NOTE_AUDIO_FADE_SAMPLES; ++i)
        {
            const double phase = M_PI * i / (NOTE_AUDIO_FADE_SAMPLES - 1);
            const double hamming = 0.54 - 0.46 * std::cos(phase);
            m_note_audio_hamming_ramp[i] =
                static_cast<float>((hamming - 0.08) / 0.92);
        }
    }
#endif

    reset();
}

template <int HarmonicsPerNote, int FilterQ, bool NoteAudioOutputs>
void FilterBankT<HarmonicsPerNote, FilterQ, NoteAudioOutputs>::reset()
{
    std::memset(m_s1, 0, sizeof(m_s1));
    std::memset(m_s2, 0, sizeof(m_s2));
    if constexpr (!NoteAudioOutputs)
    {
        std::memset(m_filterwaveformbuffer.audio_buffer_2D, 0,
                    FILTER_COUNT * WAVEFORM_SAMPLES * sizeof(float));
        std::memset(m_framebuffer.audio_buffer_2D, 0,
                    FILTER_COUNT * BUFFER_SIZE * sizeof(float));
    }
    m_current_buffer_offset = 0;
    m_waveform_sample_phase = 0;
    m_waveform_capture_column = 0;
#ifdef WITH_AUDIO_OUTPUT
    if constexpr (NoteAudioOutputs)
    {
        for (int slot = 0; slot < NUM_NOTE_AUDIO_OUTPUTS; ++slot)
        {
            m_note_audio_notes[slot] = -1;
            m_note_audio_current_notes[slot] = -1;
            m_note_audio_retiring_notes[slot] = -1;
            m_note_audio_fade_in_elapsed[slot] = NOTE_AUDIO_FADE_SAMPLES;
            m_note_audio_fade_out_elapsed[slot] = NOTE_AUDIO_FADE_SAMPLES;
        }
    }
#endif
    // The previous session's queue slot must not be written into again.
    m_output_frame = nullptr;
}

template <int HarmonicsPerNote, int FilterQ, bool NoteAudioOutputs>
void FilterBankT<HarmonicsPerNote, FilterQ, NoteAudioOutputs>::captureFrame()
{
    if constexpr (NoteAudioOutputs)
        return;

    // m_current_buffer_offset is the next write position, so it is also the
    // oldest sample of the rolling buffer. Copy the two segments in time order
    // so callers always see a linear window, whatever the host block size was.
    const int offset = m_current_buffer_offset % BUFFER_SIZE;
    for (int f = 0; f < FILTER_COUNT; ++f)
    {
        const float *src = m_filterbankbuffer.audio_buffer_2D + f * BUFFER_SIZE;
        float *dst = m_framebuffer.audio_buffer_2D + f * BUFFER_SIZE;
        const int first = BUFFER_SIZE - offset;
        std::memcpy(dst, src + offset, first * sizeof(float));
        if (offset > 0)
            std::memcpy(dst + first, src, offset * sizeof(float));
    }
}

template <int HarmonicsPerNote, int FilterQ, bool NoteAudioOutputs>
const float *FilterBankT<HarmonicsPerNote, FilterQ, NoteAudioOutputs>::analysisFrame()
{
    if constexpr (NoteAudioOutputs)
        return nullptr;

    if (m_output_frame != nullptr)
        return m_output_frame;
    if (m_current_buffer_offset % BUFFER_SIZE == 0)
        return m_filterbankbuffer.audio_buffer_2D;
    captureFrame();
    return m_framebuffer.audio_buffer_2D;
}

template <int HarmonicsPerNote, int FilterQ, bool NoteAudioOutputs>
void FilterBankT<HarmonicsPerNote, FilterQ, NoteAudioOutputs>::process(
    int nsamples, int pos, int output_pos)
{
    if (m_current_buffer_offset + nsamples > BUFFER_SIZE)
        m_current_buffer_offset = 0;
    if (nsamples > BUFFER_SIZE)
        nsamples = BUFFER_SIZE;

    const int out_pos = output_pos >= 0 ? output_pos : pos;
#ifdef WITH_AUDIO_OUTPUT
    const int selectednote = m_note_select ? static_cast<int>(*m_note_select) : -1;
    const int selectedharmonic = m_harmonic_select ? static_cast<int>(*m_harmonic_select) : -1;
    bool note_audio_connected = false;
    if constexpr (NoteAudioOutputs)
    {
        for (float *output : m_note_audio_outputs)
            note_audio_connected = note_audio_connected || output != nullptr;
    }
    const int audio_frames =
        (m_filter_output_buffer || note_audio_connected)
            ? std::clamp(m_hostbuffer_size - out_pos, 0, nsamples)
            : 0;
    if constexpr (NoteAudioOutputs)
    {
        for (float *output : m_note_audio_outputs)
        {
            if (output != nullptr)
                std::fill(output + out_pos, output + out_pos + audio_frames, 0.0f);
        }
    }
#endif

    const float gain = powf(10.0f, *m_gain_db * 0.05f);
    const float *const input = m_input + pos;
    float *out_base = nullptr;
    if constexpr (!NoteAudioOutputs)
        out_base = m_output_frame != nullptr
                       ? m_output_frame
                       : m_filterbankbuffer.audio_buffer_2D;
    const int stride = BUFFER_SIZE;
    const int base = m_current_buffer_offset;

    bool capture_any = false;
    if constexpr (!NoteAudioOutputs)
    {
        for (int n = 0; n < nsamples; ++n)
        {
            m_waveform_sample_phase += WAVEFORM_SAMPLES;
            if (m_waveform_sample_phase >= WAVEFORM_CAPTURE_INTERVAL)
            {
                m_waveform_sample_phase -= WAVEFORM_CAPTURE_INTERVAL;
                m_capture_column[n] = static_cast<int16_t>(m_waveform_capture_column);
                m_waveform_capture_column =
                    (m_waveform_capture_column + 1) % WAVEFORM_SAMPLES;
                capture_any = true;
            }
            else
            {
                m_capture_column[n] = -1;
            }
        }
    }

    static_assert(FILTER_COUNT % simd4::lanes == 0,
                  "the filter bank is processed in groups of four filters");
    static_assert(HarmonicsPerNote % simd4::lanes == 0,
                  "note harmonics must be aligned to the SIMD group width");
    constexpr int groups_per_note = HarmonicsPerNote / simd4::lanes;

    for (int g = 0; g < FILTER_COUNT / simd4::lanes; ++g)
    {
        const int f = g * simd4::lanes;

        const simd4::v4 b0_0 = simd4::load(&m_b0[0][f]);
        const simd4::v4 b1_0 = simd4::load(&m_b1[0][f]);
        const simd4::v4 b2_0 = simd4::load(&m_b2[0][f]);
        const simd4::v4 a1_0 = simd4::load(&m_a1[0][f]);
        const simd4::v4 a2_0 = simd4::load(&m_a2[0][f]);
        const simd4::v4 b0_1 = simd4::load(&m_b0[1][f]);
        const simd4::v4 b1_1 = simd4::load(&m_b1[1][f]);
        const simd4::v4 b2_1 = simd4::load(&m_b2[1][f]);
        const simd4::v4 a1_1 = simd4::load(&m_a1[1][f]);
        const simd4::v4 a2_1 = simd4::load(&m_a2[1][f]);

        simd4::v4 s1_0 = simd4::load(&m_s1[0][f]);
        simd4::v4 s2_0 = simd4::load(&m_s2[0][f]);
        simd4::v4 s1_1 = simd4::load(&m_s1[1][f]);
        simd4::v4 s2_1 = simd4::load(&m_s2[1][f]);

        float *rows[simd4::lanes]{};
        float *waveform_rows[simd4::lanes]{};
        if constexpr (!NoteAudioOutputs)
        {
            for (int l = 0; l < simd4::lanes; ++l)
            {
                rows[l] = out_base + (f + l) * stride + base;
                waveform_rows[l] = m_filterwaveformbuffer.audio_buffer_2D +
                                   (f + l) * WAVEFORM_SAMPLES;
            }
        }

#ifdef WITH_AUDIO_OUTPUT
        int note_output_slot = -1;
        int retiring_note_output_slot = -1;
        if constexpr (NoteAudioOutputs)
        {
            const int note = g / groups_per_note;
            for (int slot = 0; slot < NUM_NOTE_AUDIO_OUTPUTS; ++slot)
            {
                if (m_note_audio_current_notes[slot] == note)
                    note_output_slot = slot;
                if (m_note_audio_retiring_notes[slot] == note)
                    retiring_note_output_slot = slot;
            }
        }
        const bool group_selected = !NoteAudioOutputs &&
                                    selectedharmonic >= 0 && g == selectednote;
#endif

        for (int n = 0; n < nsamples; ++n)
        {
            // Every filter sees the same gained input sample.
            const float xf = gain * input[n];
            const simd4::v4 x = simd4::set1(xf);

            const simd4::v4 y0 = biquad_section(x, b0_0, b1_0, b2_0, a1_0, a2_0, s1_0, s2_0);
            const simd4::v4 y1 = biquad_section(y0, b0_1, b1_1, b2_1, a1_1, a2_1, s1_1, s2_1);

            if constexpr (!NoteAudioOutputs)
            {
                const simd4::v4 rectified = simd4::abs(y1);
                simd4::store_rows(rows, n, rectified);

                if (capture_any)
                {
                    const int column = m_capture_column[n];
                    if (column >= 0)
                        for (int l = 0; l < simd4::lanes; ++l)
                            waveform_rows[l][column] =
                                simd4::lane(rectified, l);
                }
            }

#ifdef WITH_AUDIO_OUTPUT
            if constexpr (NoteAudioOutputs)
            {
                if (note_output_slot >= 0 &&
                    m_note_audio_outputs[note_output_slot] != nullptr &&
                    n < audio_frames)
                {
                    const int fade_index =
                        m_note_audio_fade_in_elapsed[note_output_slot] + n;
                    const float fade_gain =
                        fade_index < NOTE_AUDIO_FADE_SAMPLES
                            ? m_note_audio_hamming_ramp[fade_index]
                            : 1.0f;
                    m_note_audio_outputs[note_output_slot][out_pos + n] +=
                        fade_gain * simd4::ordered_sum(y1);
                }
                if (retiring_note_output_slot >= 0 &&
                    m_note_audio_outputs[retiring_note_output_slot] != nullptr &&
                    n < audio_frames)
                {
                    const int fade_index =
                        m_note_audio_fade_out_elapsed[retiring_note_output_slot] + n;
                    const float fade_gain =
                        fade_index < NOTE_AUDIO_FADE_SAMPLES
                            ? 1.0f - m_note_audio_hamming_ramp[fade_index]
                            : 0.0f;
                    m_note_audio_outputs[retiring_note_output_slot][out_pos + n] +=
                        fade_gain * simd4::ordered_sum(y1);
                }
            }
            else
            {
                // Legacy selected-filter audio output, unchanged from the
                // inference bank's four harmonics.
                if (m_filter_output_buffer && group_selected && n < audio_frames)
                {
                    float *const filter_out = m_filter_output_buffer + out_pos + n;
                    if (selectedharmonic < NUM_HARMONICS)
                        *filter_out = xf;
                    else
                        *filter_out = simd4::ordered_sum(y1);
                }
            }
#endif
        }

        simd4::store(&m_s1[0][f], s1_0);
        simd4::store(&m_s2[0][f], s2_0);
        simd4::store(&m_s1[1][f], s1_1);
        simd4::store(&m_s2[1][f], s2_1);
    }

    m_current_buffer_offset += nsamples;
    if (m_current_buffer_offset >= BUFFER_SIZE)
    {
        m_current_buffer_offset = 0;
    }
#ifdef WITH_AUDIO_OUTPUT
    if constexpr (NoteAudioOutputs)
    {
        for (int slot = 0; slot < NUM_NOTE_AUDIO_OUTPUTS; ++slot)
        {
            m_note_audio_fade_in_elapsed[slot] =
                std::min(NOTE_AUDIO_FADE_SAMPLES,
                         m_note_audio_fade_in_elapsed[slot] + nsamples);
            if (m_note_audio_retiring_notes[slot] >= 0)
            {
                m_note_audio_fade_out_elapsed[slot] += nsamples;
                if (m_note_audio_fade_out_elapsed[slot] >= NOTE_AUDIO_FADE_SAMPLES)
                {
                    m_note_audio_retiring_notes[slot] = -1;
                    m_note_audio_fade_out_elapsed[slot] = NOTE_AUDIO_FADE_SAMPLES;
                }
            }
        }
    }
#endif
}

#ifdef WITH_AUDIO_OUTPUT
template <int HarmonicsPerNote, int FilterQ, bool NoteAudioOutputs>
void FilterBankT<HarmonicsPerNote, FilterQ, NoteAudioOutputs>::
    setNoteAudioOutputBuffer(int slot, float *output)
{
    if constexpr (NoteAudioOutputs)
    {
        if (slot >= 0 && slot < NUM_NOTE_AUDIO_OUTPUTS)
            m_note_audio_outputs[slot] = output;
    }
}

template <int HarmonicsPerNote, int FilterQ, bool NoteAudioOutputs>
void FilterBankT<HarmonicsPerNote, FilterQ, NoteAudioOutputs>::
    setNoteAudioNotes(const int *notes)
{
    if constexpr (NoteAudioOutputs)
    {
        for (int slot = 0; slot < NUM_NOTE_AUDIO_OUTPUTS; ++slot)
        {
            const int note = notes != nullptr ? notes[slot] : -1;
            if (note == m_note_audio_notes[slot])
                continue;

            m_note_audio_notes[slot] = note;
            m_note_audio_retiring_notes[slot] = m_note_audio_current_notes[slot];
            m_note_audio_fade_out_elapsed[slot] = 0;
            m_note_audio_current_notes[slot] = note;
            m_note_audio_fade_in_elapsed[slot] =
                note >= 0 ? 0 : NOTE_AUDIO_FADE_SAMPLES;
        }
    }
}
#endif

template class FilterBankT<NUM_HARMONICS, Q_FACTOR, false>;
#ifdef WITH_AUDIO_OUTPUT
template class FilterBankT<
    NUM_HARMONICS + NUM_AUDIO_OUTPUT_EXTRA_HARMONICS, 12, true>;
#endif
