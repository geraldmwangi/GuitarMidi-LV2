#include <guitarmidi/filterbank.hpp>
#include <guitarmidi/fretboardrepresentation.hpp>
#include <guitarmidi/butterworth.hpp>

#include <array>
#include <cmath>
#include <cstdio>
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

struct HarmonicFilter
{
    float b0[2]{};
    float b1[2]{};
    float b2[2]{};
    float a1[2]{};
    float a2[2]{};
    float s1[2]{};
    float s2[2]{};
};

std::vector<float> referenceHarmonics(const std::vector<float> &input,
                                      double fundamental, int first, int last,
                                      int q = Q_FACTOR)
{
    std::vector<HarmonicFilter> filters(last - first + 1);
    for (int harmonic = first; harmonic <= last; ++harmonic)
    {
        const double fc = fundamental * harmonic;
        auto &filter = filters[harmonic - first];
        GuitarMidi::design_butterworth_bandpass_N2(
            fc, fc / q, 48000.0,
            filter.b0, filter.b1, filter.b2, filter.a1, filter.a2);
    }

    std::vector<float> output(input.size(), 0.0f);
    for (size_t sample = 0; sample < input.size(); ++sample)
    {
        float sum = 0.0f;
        for (auto &filter : filters)
        {
            const float y0 = filter.b0[0] * input[sample] + filter.s1[0];
            filter.s1[0] = (filter.b1[0] * input[sample] - filter.a1[0] * y0) +
                           filter.s2[0];
            filter.s2[0] = filter.b2[0] * input[sample] - filter.a2[0] * y0;
            const float y1 = filter.b0[1] * y0 + filter.s1[1];
            filter.s1[1] = (filter.b1[1] * y0 - filter.a1[1] * y1) +
                           filter.s2[1];
            filter.s2[1] = filter.b2[1] * y0 - filter.a2[1] * y1;
            sum += y1;
        }
        output[sample] = sum;
    }
    return output;
}

bool close(float actual, float expected)
{
    return std::fabs(actual - expected) < 1e-5f;
}

float hammingFadeIn(int sample)
{
    constexpr int fadeSamples = NATIVE_SAMPLERATE / 200;
    if (sample >= fadeSamples)
        return 1.0f;
    const double phase = M_PI * sample / (fadeSamples - 1);
    const double hamming = 0.54 - 0.46 * std::cos(phase);
    return static_cast<float>((hamming - 0.08) / 0.92);
}
}

int main()
{
    constexpr int kSamples = BUFFER_SIZE * 2;
    constexpr int kBlockSize = kSamples;
    GuitarMidi::FretBoardRepresentation representation;
    const auto filters = representation.get_filterrepresentations();
    const double note2Frequency = filters.at(2 * NUM_HARMONICS).center_freq;
    const double note5Frequency = filters.at(5 * NUM_HARMONICS).center_freq;
    std::vector<float> input(kSamples, 0.0f);
    for (int i = 0; i < kSamples; ++i)
    {
        const double t = static_cast<double>(i) / 48000.0;
        for (int harmonic = 5; harmonic <= 8; ++harmonic)
        {
            input[i] += static_cast<float>(
                0.02 * std::sin(2.0 * M_PI * note2Frequency * harmonic * t));
            input[i] += static_cast<float>(
                0.02 * std::sin(2.0 * M_PI * note5Frequency * harmonic * t));
        }
    }
    const auto note2Lower = referenceHarmonics(input, note2Frequency, 1, NUM_HARMONICS);
    const auto note5Lower = referenceHarmonics(input, note5Frequency, 1, NUM_HARMONICS);
    const auto note2Audio = referenceHarmonics(
        input, note2Frequency, 1,
        NUM_HARMONICS + NUM_AUDIO_OUTPUT_EXTRA_HARMONICS, 12);
    const auto note5Audio = referenceHarmonics(
        input, note5Frequency, 1,
        NUM_HARMONICS + NUM_AUDIO_OUTPUT_EXTRA_HARMONICS, 12);
    float gain = 0.0f;
    std::array<std::vector<float>, NUM_NOTE_AUDIO_OUTPUTS> outputs;
    for (auto &output : outputs)
        output.assign(kBlockSize, -1.0f);

    GuitarMidi::NoteAudioFilterBank routed;
    routed.setup(filters, 48000, kBlockSize);
    routed.setGain(&gain);
    routed.setInput(input.data());
    routed.setHostBufferSize(kBlockSize);
    for (int slot = 0; slot < NUM_NOTE_AUDIO_OUTPUTS; ++slot)
        routed.setNoteAudioOutputBuffer(slot, outputs[slot].data());

    float selectedNote = 2.0f;
    float sumHarmonics = 4.0f;
    std::array<std::vector<float>, 2> referenceAudio = {
        std::vector<float>(kBlockSize, 0.0f),
        std::vector<float>(kBlockSize, 0.0f)};
    std::array<GuitarMidi::FilterBank, 2> reference;
    for (int i = 0; i < 2; ++i)
    {
        reference[i].setup(filters, 48000, kBlockSize);
        reference[i].setGain(&gain);
        reference[i].setInput(input.data());
        reference[i].setHostBufferSize(kBlockSize);
        reference[i].setAudioOutputBuffer(referenceAudio[i].data());
        reference[i].setNoteSelectControl(&selectedNote);
        reference[i].setHarmonicSelectControl(&sumHarmonics);
    }

    int noteOrder[NUM_NOTE_AUDIO_OUTPUTS] = {2, 5, -1, -1, -1, -1};
    routed.setNoteAudioNotes(noteOrder);
    routed.process(BUFFER_SIZE, 0);
    reference[0].process(BUFFER_SIZE, 0);
    selectedNote = 5.0f;
    reference[1].process(BUFFER_SIZE, 0);

    bool hasAudio = false;
    for (int i = 0; i < BUFFER_SIZE; ++i)
    {
        hasAudio = hasAudio || outputs[0][i] != 0.0f;
    }
    CHECK(hasAudio);
    for (int slot = 2; slot < NUM_NOTE_AUDIO_OUTPUTS; ++slot)
        for (int i = 0; i < BUFFER_SIZE; ++i)
            CHECK(outputs[slot][i] == 0.0f);

    for (int i = 0; i < BUFFER_SIZE; ++i)
    {
        CHECK(close(referenceAudio[0][i], note2Lower[i]));
        CHECK(close(referenceAudio[1][i], note5Lower[i]));
        CHECK(close(outputs[0][i], note2Audio[i] * hammingFadeIn(i)));
        CHECK(close(outputs[1][i], note5Audio[i] * hammingFadeIn(i)));
    }

    // Once a note ends, the now-free output slot can carry another note.
    noteOrder[0] = 5;
    noteOrder[1] = -1;
    routed.setNoteAudioNotes(noteOrder);
    routed.process(BUFFER_SIZE, BUFFER_SIZE);
    reference[1].process(BUFFER_SIZE, BUFFER_SIZE);
    for (int i = BUFFER_SIZE; i < kBlockSize; ++i)
    {
        const int fadeSample = i - BUFFER_SIZE;
        const float fadeIn = hammingFadeIn(fadeSample);
        const float fadeOut = 1.0f - fadeIn;
        CHECK(close(referenceAudio[1][i], note5Lower[i]));
        CHECK(close(outputs[0][i],
                    note5Audio[i] * fadeIn + note2Audio[i] * fadeOut));
        CHECK(close(outputs[1][i], note5Audio[i] * fadeOut));
    }

    if (failures == 0)
        std::printf("test_filterbank_audio: OK\n");
    else
        std::printf("test_filterbank_audio: %d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
