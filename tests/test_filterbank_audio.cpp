#include <guitarmidi/filterbank.hpp>
#include <guitarmidi/fretboardrepresentation.hpp>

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
}

int main()
{
    constexpr int kSamples = BUFFER_SIZE * 2;
    constexpr int kBlockSize = kSamples;
    std::vector<float> input(kSamples);
    for (int i = 0; i < kSamples; ++i)
        input[i] = static_cast<float>(0.3 * std::sin(2.0 * M_PI * 196.0 * i / 48000.0));

    GuitarMidi::FretBoardRepresentation representation;
    const auto filters = representation.get_filterrepresentations();
    float gain = 0.0f;
    std::array<std::vector<float>, NUM_NOTE_AUDIO_OUTPUTS> outputs;
    for (auto &output : outputs)
        output.assign(kBlockSize, -1.0f);

    GuitarMidi::FilterBank routed;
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
        CHECK(outputs[0][i] == referenceAudio[0][i]);
        CHECK(outputs[1][i] == referenceAudio[1][i]);
        hasAudio = hasAudio || outputs[0][i] != 0.0f;
    }
    CHECK(hasAudio);
    for (int slot = 2; slot < NUM_NOTE_AUDIO_OUTPUTS; ++slot)
        for (int i = 0; i < BUFFER_SIZE; ++i)
            CHECK(outputs[slot][i] == 0.0f);

    // Once a note ends, the now-free output slot can carry another note.
    noteOrder[0] = 5;
    noteOrder[1] = -1;
    routed.setNoteAudioNotes(noteOrder);
    routed.process(BUFFER_SIZE, BUFFER_SIZE);
    reference[1].process(BUFFER_SIZE, BUFFER_SIZE);
    for (int i = BUFFER_SIZE; i < kBlockSize; ++i)
    {
        CHECK(outputs[0][i] == referenceAudio[1][i]);
        CHECK(outputs[1][i] == 0.0f);
    }

    if (failures == 0)
        std::printf("test_filterbank_audio: OK\n");
    else
        std::printf("test_filterbank_audio: %d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
