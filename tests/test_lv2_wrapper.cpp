/* GuitarMidi-LV2 Library
 * Copyright (C) 2022 Gerald Mwangi
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as
 * published by the Free Software Foundation; either version 3 of the
 * License, or (at your option) any later version.
 * See the GNU Lesser General Public License for more details.
 */
/*
 * Minimal LV2 host around the plugin's own shared library.
 *
 * The pipeline tests drive FretBoardAPI directly; this one drives the LV2
 * wrapper the way a real host does: urid:map and options features, port
 * connection (by the indices parsed from the TTL that matches the build), MIDI
 * events read back out of the atom port, the hand-off bound and free-wheeling
 * control ports, and deactivate/activate through the descriptor.
 *
 * It also lints the TTL against the wrapper's advertised contract:
 *  - no lv2:hardRTCapable (run() is not hard-real-time),
 *  - the hand-off bound port is not designated lv2:latency (it is a
 *    diagnostic figure, not a compensable delay),
 *  - the lv2:freeWheeling port is declared.
 */
#include <lv2/core/lv2.h>
#include <lv2/atom/atom.h>
#include <lv2/atom/util.h>
#include <lv2/urid/urid.h>
#include <lv2/options/options.h>
#include <lv2/buf-size/buf-size.h>
#include <lv2/midi/midi.h>
#include <guitarmidi/config.hpp>
#include <guitarmidi/common.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace
{

int failures = 0;

void check(bool condition, const std::string &what, int line)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, line, what.c_str());
        ++failures;
    }
}

#define CHECK(condition) check((condition), #condition, __LINE__)
#define CHECK_MSG(condition, message) check((condition), (message), __LINE__)

constexpr int kSampleRate = 48000;
constexpr uint32_t kMidiCapacity = 1u << 14;
constexpr uint32_t kDebugCapacity = 1u << 16;

/* ------------------------------------------------------------------ */
/* TTL parsing: port indices by symbol, plus the lint checks. */

std::map<std::string, uint32_t> parseTtlPorts(const std::string &ttl)
{
    std::map<std::string, uint32_t> ports;
    size_t cursor = 0;
    while (true)
    {
        const size_t indexAt = ttl.find("lv2:index", cursor);
        if (indexAt == std::string::npos)
            break;
        const char *begin = ttl.c_str() + indexAt + strlen("lv2:index");
        char *end = nullptr;
        const long index = std::strtol(begin, &end, 10);
        if (end == begin)
        {
            cursor = indexAt + 1;
            continue;
        }
        // The symbol of the same port block: the next lv2:symbol before the
        // next lv2:index.
        const size_t symbolAt = ttl.find("lv2:symbol", indexAt);
        const size_t nextIndexAt = ttl.find("lv2:index", indexAt + 1);
        if (symbolAt != std::string::npos &&
            (nextIndexAt == std::string::npos || symbolAt < nextIndexAt))
        {
            const size_t quote1 = ttl.find('"', symbolAt);
            const size_t quote2 = quote1 == std::string::npos ? std::string::npos
                                                               : ttl.find('"', quote1 + 1);
            if (quote1 != std::string::npos && quote2 != std::string::npos)
                ports[ttl.substr(quote1 + 1, quote2 - quote1 - 1)] =
                    static_cast<uint32_t>(index);
        }
        cursor = indexAt + 1;
    }
    return ports;
}

bool ttlContains(const std::string &ttl, const std::string &needle)
{
    return ttl.find(needle) != std::string::npos;
}

std::string readTtl(const char *path)
{
    std::ifstream file(path);
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}

/* ------------------------------------------------------------------ */

/* A URID map that assigns small integers in first-seen order; enough for a
 * single-instance test host. */
struct Urmap
{
    std::map<std::string, LV2_URID> ids;
    LV2_URID_Map map{this, map_uri};

    static LV2_URID map_uri(LV2_URID_Map_Handle handle, const char *uri)
    {
        Urmap *self = static_cast<Urmap *>(handle);
        auto it = self->ids.find(uri);
        if (it != self->ids.end())
            return it->second;
        const LV2_URID id = static_cast<LV2_URID>(self->ids.size() + 1);
        self->ids[uri] = id;
        return id;
    }

    LV2_URID operator[](const char *uri) { return map_uri(this, uri); }
};

double noteFrequency(int midi)
{
    return 440.0 * std::pow(2.0, (midi - 69) / 12.0);
}

/* Same synthetic pluck as the pipeline tests. */
void addPluck(std::vector<float> &buffer, int start, int midi, double amplitude)
{
    const double f0 = noteFrequency(midi);
    const int length = std::min<int>(static_cast<int>(kSampleRate * 0.4),
                                     static_cast<int>(buffer.size()) - start);
    for (int i = 0; i < length; ++i)
    {
        const double t = static_cast<double>(i) / kSampleRate;
        const double attack = std::min(1.0, t / 0.002);
        const double envelope = attack * std::exp(-t / 0.18);
        double sample = 0.0;
        for (int h = 1; h <= 10; ++h)
        {
            const double frequency = f0 * h;
            if (frequency > kSampleRate * 0.45)
                break;
            sample += std::sin(2.0 * M_PI * frequency * t) / h;
        }
        buffer[start + i] += static_cast<float>(amplitude * envelope * sample * 0.3);
    }
}

struct Event
{
    int64_t frame;
    uint8_t note;
    uint8_t velocity;
    bool on;
};

/* One plugin instance plus everything a host connects to it. */
struct Fixture
{
    const LV2_Descriptor *descriptor = nullptr;
    LV2_Handle instance = nullptr;
    Urmap &host;
    const std::map<std::string, uint32_t> &ports;

    std::vector<uint8_t> midi_buffer = std::vector<uint8_t>(kMidiCapacity);
    std::vector<uint8_t> debug_buffer = std::vector<uint8_t>(kDebugCapacity);
    /* Scratch buffers for the optional audio-output ports. */
    std::vector<float> audio_scratch = std::vector<float>(16384, 0.0f);
    std::vector<std::vector<float>> note_audio_outputs =
        std::vector<std::vector<float>>(NUM_NOTE_AUDIO_OUTPUTS,
                                        std::vector<float>(16384, 0.0f));
    LV2_Options_Option options[3]{};
    LV2_Feature map_feature{};
    LV2_Feature options_feature{LV2_OPTIONS__options, options};
    float gain = 20.0f;
    float expressivity = 7.0f;
    float onsetSmoothing = 0.3f;
    float offsetSmoothing = 0.3f;
    float onsetThreshold = 0.80f;
    float offsetThreshold = 0.10f;
    float onsetEnergy = -66.0f;
    float offsetEnergy = -66.0f;
    float noteSelect = 0.0f;
    float harmonicSelect = 4.0f;
    float latency = -1.0f;
    float freewheel = 0.0f;

    std::vector<Event> events;
    int64_t blockStart = 0;
    bool events_in_block = true;
    bool saw_note_audio = false;

    Fixture(Urmap &urids, const std::map<std::string, uint32_t> &portMap)
        : host(urids), ports(portMap) {}

    ~Fixture()
    {
        if (instance)
            descriptor->cleanup(instance);
    }

    uint32_t port(const char *symbol) const
    {
        const auto it = ports.find(symbol);
        CHECK_MSG(it != ports.end(), std::string("the TTL must declare port ") + symbol);
        return it == ports.end() ? 0 : it->second;
    }

    bool instantiate(int max_block_length, int sample_rate, bool announce_options)
    {
        descriptor = lv2_descriptor(0);
        CHECK_MSG(descriptor != nullptr, "the library must export a plugin");
        if (!descriptor)
            return false;

        map_feature = {LV2_URID__map, &host.map};
        std::vector<const LV2_Feature *> features{&map_feature};

        double rate = sample_rate;
        int32_t block = max_block_length;
        if (announce_options)
        {
            options[0] = {LV2_OPTIONS_INSTANCE, 0, host[LV2_CORE__sampleRate],
                          sizeof(double), host[LV2_ATOM__Double], &rate};
            options[1] = {LV2_OPTIONS_INSTANCE, 0, host[LV2_BUF_SIZE__maxBlockLength],
                          sizeof(int32_t), host[LV2_ATOM__Int], &block};
            options[2] = {LV2_OPTIONS_INSTANCE, 0, 0, 0, 0, nullptr};
            features.push_back(&options_feature);
        }
        features.push_back(nullptr);

        instance = descriptor->instantiate(descriptor, sample_rate,
                                           GUITARMIDI_TEST_MODEL_DIR,
                                           features.data());
        CHECK_MSG(instance != nullptr, "instantiate must succeed");
        if (!instance)
            return false;

        auto *midi = reinterpret_cast<LV2_Atom_Sequence *>(midi_buffer.data());
        auto *debug = reinterpret_cast<LV2_Atom_Sequence *>(debug_buffer.data());
        midi->atom.size = kMidiCapacity;
        debug->atom.size = kDebugCapacity;

        descriptor->connect_port(instance, port("in"), nullptr); // set per block
        descriptor->connect_port(instance, port("midiout"), midi);
        descriptor->connect_port(instance, port("gain"), &gain);
        descriptor->connect_port(instance, port("expressivity"), &expressivity);
        descriptor->connect_port(instance, port("onsetsmoothing"), &onsetSmoothing);
        descriptor->connect_port(instance, port("offsetsmoothing"), &offsetSmoothing);
        descriptor->connect_port(instance, port("onsetconfthr"), &onsetThreshold);
        descriptor->connect_port(instance, port("offsetconfthr"), &offsetThreshold);
        descriptor->connect_port(instance, port("onsetlevel"), &onsetEnergy);
        descriptor->connect_port(instance, port("offsetlevel"), &offsetEnergy);
        descriptor->connect_port(instance, port("debugdata"), debug);
        descriptor->connect_port(instance, port("latency"), &latency);
        descriptor->connect_port(instance, port("lv2_freewheel"), &freewheel);
        // Optional ports of the audio-output build.
        if (ports.count("out"))
            descriptor->connect_port(instance, port("out"), audio_scratch.data());
        if (ports.count("filterout"))
            descriptor->connect_port(instance, port("filterout"), audio_scratch.data());
        if (ports.count("noteselect"))
            descriptor->connect_port(instance, port("noteselect"), &noteSelect);
        if (ports.count("harmonicselect"))
            descriptor->connect_port(instance, port("harmonicselect"), &harmonicSelect);
        for (int slot = 0; slot < NUM_NOTE_AUDIO_OUTPUTS; ++slot)
        {
            const std::string symbol = "noteout" + std::to_string(slot + 1);
            if (ports.count(symbol))
                descriptor->connect_port(instance, port(symbol.c_str()),
                                          note_audio_outputs[slot].data());
        }

        descriptor->activate(instance);
        return true;
    }

    void prepare_buffers()
    {
        // The plugin forges over the whole buffer, using atom.size as the
        // capacity; hosts reset it before every run.
        auto *midi = reinterpret_cast<LV2_Atom_Sequence *>(midi_buffer.data());
        auto *debug = reinterpret_cast<LV2_Atom_Sequence *>(debug_buffer.data());
        midi->atom.size = kMidiCapacity;
        debug->atom.size = kDebugCapacity;
    }

    void collect_events()
    {
        auto *midi = reinterpret_cast<LV2_Atom_Sequence *>(midi_buffer.data());
        const LV2_URID midi_event = host[LV2_MIDI__MidiEvent];
        LV2_ATOM_SEQUENCE_FOREACH(midi, ev)
        {
            if (ev->body.type != midi_event || ev->body.size < 3)
                continue;
            const uint8_t *msg = reinterpret_cast<const uint8_t *>(LV2_ATOM_BODY(&ev->body));
            if ((msg[0] & 0xF0) != 0x90)
                continue;
            events.push_back({blockStart + static_cast<int64_t>(ev->time.frames),
                              msg[1], msg[2], msg[2] > 0});
        }
    }

    /** Feeds `audio` in blocks of `block_size`; paced to real time if
     * `realtime`. Returns the number of note-ons for `pitches`. */
    int run_phrase(const std::vector<float> &audio, int block_size, bool realtime,
                    const std::vector<int> &pitches, const std::vector<int> &onsets,
                    int upto = -1)
    {
        const int total = upto < 0 ? static_cast<int>(audio.size()) : upto;
        std::vector<float> block(block_size, 0.0f);
        const auto startTime = std::chrono::steady_clock::now();
        int processed = 0;
        int detected = 0;
        std::vector<char> matched(pitches.size(), 0);
        while (processed < total)
        {
            const int n = std::min(block_size, total - processed);
            std::fill(block.begin(), block.end(), 0.0f);
            std::memcpy(block.data(), audio.data() + processed, n * sizeof(float));
            if (realtime)
            {
                const auto due = startTime +
                                 std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                     std::chrono::duration<double>(
                                         static_cast<double>(processed) / kSampleRate));
                std::this_thread::sleep_until(due);
            }
            prepare_buffers();
            for (auto &output : note_audio_outputs)
                std::fill(output.begin(), output.begin() + n, 0.0f);
            blockStart = processed;
            descriptor->connect_port(instance, port("in"), block.data());
            const size_t seen = events.size();
            descriptor->run(instance, n);
            for (const auto &output : note_audio_outputs)
                for (int i = 0; i < n; ++i)
                    saw_note_audio = saw_note_audio || std::fabs(output[i]) > 1e-8f;
            collect_events();
            for (size_t e = seen; e < events.size(); ++e)
                if (events[e].frame < blockStart || events[e].frame - blockStart >= n)
                    events_in_block = false;
            processed += n;

            for (size_t i = 0; i < pitches.size(); ++i)
            {
                if (matched[i])
                    continue;
                const int windowEnd = (i + 1 < onsets.size())
                                          ? onsets[i + 1]
                                          : onsets[i] + static_cast<int>(0.45 * kSampleRate);
                for (const Event &event : events)
                {
                    if (event.on && event.note == pitches[i] &&
                        event.frame >= onsets[i] && event.frame < windowEnd)
                    {
                        matched[i] = 1;
                        ++detected;
                        break;
                    }
                }
            }
        }
        return detected;
    }
};

std::vector<int> make_phrase(std::vector<float> &audio, const std::vector<int> &pitches,
                             double lead_in, double spacing)
{
    audio.assign(static_cast<int>((lead_in + pitches.size() * spacing + 0.5) * kSampleRate), 0.0f);
    std::vector<int> onsets;
    for (size_t i = 0; i < pitches.size(); ++i)
    {
        const int start = static_cast<int>((lead_in + i * spacing) * kSampleRate);
        onsets.push_back(start);
        addPluck(audio, start, pitches[i], 0.25);
    }
    return onsets;
}

/* The base hand-off bound in host frames: the schedule starts sized for one
 * analysis hop, whatever the host announces, and only grows with the blocks
 * actually observed. */
uint32_t expected_base_bound(int rate)
{
    return GuitarMidi::nativeToHostFrames((1 + PIPELINE_LATENCY_HOPS) * BUFFER_SIZE, rate);
}

uint32_t expected_bound_for_block(int rate, int block)
{
    const uint32_t hops = PIPELINE_LATENCY_HOPS - 1 +
                          static_cast<uint32_t>((block + BUFFER_SIZE - 1) / BUFFER_SIZE);
    return GuitarMidi::nativeToHostFrames((1 + hops) * BUFFER_SIZE, rate);
}

} // namespace

int main()
{
    // The TTL of this build: ports, and the contract the wrapper advertises.
    const std::string ttl = readTtl(GUITARMIDI_TEST_TTL);
    CHECK_MSG(!ttl.empty(), "the plugin TTL must be readable");
    const std::map<std::string, uint32_t> ports = parseTtlPorts(ttl);
    CHECK_MSG(ports.count("in") && ports.count("midiout") && ports.count("latency") &&
                  ports.count("lv2_freewheel") && ports.count("debugdata"),
              "the TTL must declare the wrapper's ports");
    CHECK_MSG(!ttlContains(ttl, "hardRTCapable"),
              "the TTL must not claim lv2:hardRTCapable (run() is not hard-RT)");
    CHECK_MSG(!ttlContains(ttl, "lv2:designation\t\t\tlv2:latency") &&
                  !ttlContains(ttl, "lv2:designation lv2:latency"),
              "the hand-off bound port must not be designated lv2:latency: the "
              "end-to-end detection delay is pitch-dependent and cannot be "
              "compensated from a static figure");
    CHECK_MSG(ttlContains(ttl, "lv2:freeWheeling"),
              "the TTL must declare the free-wheeling port");
#ifdef WITH_AUDIO_OUTPUT
    for (int slot = 0; slot < NUM_NOTE_AUDIO_OUTPUTS; ++slot)
    {
        const std::string symbol = "noteout" + std::to_string(slot + 1);
        CHECK_MSG(ports.count(symbol) != 0,
                  "the audio-output TTL must declare all six per-note ports");
        if (ports.count(symbol))
            CHECK_MSG(ports.at(symbol) == static_cast<uint32_t>(17 + slot),
                      "per-note audio ports must have the expected index");
    }
#else
    CHECK_MSG(!ports.count("noteout1"),
              "the normal plugin variant must not advertise audio-output ports");
#endif

    Urmap host;
    const std::vector<int> pitches = {40, 45, 50};
    const double spacing = 0.7;

    // The hand-off bound port reflects the announced sample rate, but NOT the
    // announced maximum block length: a host that reserves 8192 frames for
    // offline export and runs 256-frame blocks must not get an 8192-frame
    // schedule (181 ms against a real ~33 ms delay).
    for (auto [rate, block, announce] : std::vector<std::tuple<int, int, bool>>{
             {48000, 256, true}, {44100, 256, true}, {48000, 1024, true},
             {48000, 8192, true}, {48000, 256, false}})
    {
        Fixture f(host, ports);
        if (!f.instantiate(block, rate, announce))
            return 1;
        std::vector<float> audio(static_cast<int>(0.1 * kSampleRate), 0.0f);
        f.prepare_buffers();
        f.blockStart = 0;
        f.descriptor->connect_port(f.instance, f.port("in"), audio.data());
        f.descriptor->run(f.instance, static_cast<uint32_t>(audio.size()));
        CHECK_MSG(static_cast<uint32_t>(f.latency) == expected_base_bound(rate),
                  "the bound port must reflect the sample rate only, not the announced block");
        std::printf("bound port: rate %d announced block %d (options %d) -> %u (expected %u)\n",
                    rate, block, announce ? 1 : 0, static_cast<uint32_t>(f.latency),
                    expected_base_bound(rate));
        f.descriptor->deactivate(f.instance);
    }

    // The schedule grows with the blocks actually observed: after running
    // 1024-sample blocks against an instance set up for 256, the port reports
    // the 1024-frame bound.
    {
        Fixture f(host, ports);
        if (!f.instantiate(256, kSampleRate, true))
            return 1;
        std::vector<float> audio(4 * 1024, 0.0f);
        f.prepare_buffers();
        f.blockStart = 0;
        f.descriptor->connect_port(f.instance, f.port("in"), audio.data());
        f.descriptor->run(f.instance, 1024);
        const uint32_t afterFirst = static_cast<uint32_t>(f.latency);
        f.prepare_buffers();
        f.blockStart = 1024;
        f.descriptor->run(f.instance, 1024);
        const uint32_t afterSecond = static_cast<uint32_t>(f.latency);
        std::printf("bound growth: %u after one 1024 block, %u after two\n",
                    afterFirst, afterSecond);
        CHECK_MSG(afterFirst == expected_base_bound(kSampleRate),
                  "the port is written before the first larger block is processed");
        CHECK_MSG(afterSecond == expected_bound_for_block(kSampleRate, 1024),
                  "the schedule must grow to the observed block size");
        f.descriptor->deactivate(f.instance);
    }

    // A host that announces a huge maximum and then runs small blocks: the
    // phrase must still be detected, and the port must stay at the base
    // bound.
    {
        Fixture f(host, ports);
        if (!f.instantiate(8192, kSampleRate, true))
            return 1;
        std::vector<float> audio;
        const std::vector<int> onsets = make_phrase(audio, pitches, 0.35, spacing);
        const int detected = f.run_phrase(audio, 256, true, pitches, onsets);
        CHECK_MSG(detected == static_cast<int>(pitches.size()),
                  "an announced 8192 maximum must not disturb 256-block detection");
#ifdef WITH_AUDIO_OUTPUT
        CHECK_MSG(f.saw_note_audio,
                  "detected note filters must reach the per-note audio outputs");
#endif
        CHECK_MSG(static_cast<uint32_t>(f.latency) == expected_base_bound(kSampleRate),
                  "the port must not scale with an unused announced maximum");
        std::printf("announced 8192, ran 256: detected %d/%zu, bound %u\n",
                    detected, pitches.size(), static_cast<uint32_t>(f.latency));
        f.descriptor->deactivate(f.instance);
    }

    // A host without the options feature may still call run() with larger
    // blocks: the schedule grows on observation and the notes still come out.
    {
        Fixture f(host, ports);
        if (!f.instantiate(256, kSampleRate, false))
            return 1;
        std::vector<float> audio;
        const std::vector<int> onsets = make_phrase(audio, pitches, 0.35, spacing);
        const int detected = f.run_phrase(audio, 1024, true, pitches, onsets);
        CHECK_MSG(detected == static_cast<int>(pitches.size()),
                  "a host without options must still get notes at larger blocks");
        CHECK_MSG(static_cast<uint32_t>(f.latency) == expected_bound_for_block(kSampleRate, 1024),
                  "the schedule must have grown to the observed 1024-sample blocks");
        std::printf("no options, ran 1024: detected %d/%zu, bound %u\n",
                    detected, pitches.size(), static_cast<uint32_t>(f.latency));
        f.descriptor->deactivate(f.instance);
    }

    // Free-wheeling: an unpaced (offline) run must keep every note via the
    // port, at host block sizes from one sample up.
    for (int block : {1, 16, 256, 1024})
    {
        Fixture f(host, ports);
        if (!f.instantiate(block, kSampleRate, true))
            return 1;
        f.freewheel = 1.0f;
        std::vector<float> audio;
        const std::vector<int> onsets = make_phrase(audio, pitches, 0.35, spacing);
        const int detected = f.run_phrase(audio, block, false, pitches, onsets);
        CHECK_MSG(detected == static_cast<int>(pitches.size()),
                  "free-wheeling offline render must keep every note at block size " +
                      std::to_string(block));
        bool ordered = true;
        int64_t previous = -1;
        for (const Event &event : f.events)
        {
            if (event.frame < previous)
                ordered = false;
            previous = event.frame;
        }
        CHECK_MSG(ordered, "events out of order at block size " + std::to_string(block));
        CHECK_MSG(f.events_in_block,
                  "event outside its block at block size " + std::to_string(block));
        f.descriptor->deactivate(f.instance);
        std::printf("freewheel block %4d: detected %d/%zu, events %zu\n",
                    block, detected, pitches.size(), f.events.size());
    }

    // A host that renders offline without driving lv2:freeWheeling to 1 -
    // the port is connected but never toggled, or left at NULL entirely
    // (both happen: many hosts do not drive it): run() calls sustainedly
    // faster than real time switch the pipeline to the bounded hand-off on
    // their own, so the export is not silent. (The old behaviour was a
    // silent export, blessed by this very test.)
    {
        Fixture f(host, ports);
        if (!f.instantiate(256, kSampleRate, true))
            return 1;
        f.freewheel = 0.0f; // connected, never driven
        std::vector<float> audio;
        const std::vector<int> onsets = make_phrase(audio, pitches, 0.35, spacing);
        const int detected = f.run_phrase(audio, 256, false, pitches, onsets);
        CHECK_MSG(detected == static_cast<int>(pitches.size()),
                  "an unpaced render must not be silent");
        CHECK_MSG(f.events_in_block, "event outside its block in an unpaced render");
        std::printf("auto offline (port never driven): detected %d/%zu, events %zu\n",
                    detected, pitches.size(), f.events.size());
        f.descriptor->deactivate(f.instance);
    }

    // The same with the (connectionOptional) free-wheeling port at NULL.
    {
        Fixture f(host, ports);
        if (!f.instantiate(256, kSampleRate, true))
            return 1;
        f.descriptor->connect_port(f.instance, f.port("lv2_freewheel"), nullptr);
        f.freewheel = 1.0f; // must be ignored while the port is NULL
        std::vector<float> audio;
        const std::vector<int> onsets = make_phrase(audio, pitches, 0.35, spacing);
        const int detected = f.run_phrase(audio, 256, false, pitches, onsets);
        CHECK_MSG(detected == static_cast<int>(pitches.size()),
                  "an unpaced render with a NULL free-wheeling port must not be silent");
        std::printf("auto offline (NULL port): detected %d/%zu, events %zu\n",
                    detected, pitches.size(), f.events.size());
        f.descriptor->deactivate(f.instance);
    }

    // The real-time path through the wrapper at a small block size.
    {
        Fixture f(host, ports);
        if (!f.instantiate(16, kSampleRate, true))
            return 1;
        std::vector<float> audio;
        const std::vector<int> onsets = make_phrase(audio, pitches, 0.35, spacing);
        const int detected = f.run_phrase(audio, 16, true, pitches, onsets);
        CHECK_MSG(detected == static_cast<int>(pitches.size()),
                  "real-time run at block size 16 must detect the phrase");
        f.descriptor->deactivate(f.instance);
        std::printf("realtime block 16: detected %d/%zu, events %zu\n",
                    detected, pitches.size(), f.events.size());
    }

    // A deactivate/activate cycle through the descriptor: the plugin must
    // keep working afterwards (the worker restart).
    {
        Fixture f(host, ports);
        if (!f.instantiate(256, kSampleRate, true))
            return 1;
        f.freewheel = 1.0f;
        std::vector<float> audio;
        const std::vector<int> onsets = make_phrase(audio, pitches, 0.35, spacing);
        const int half = static_cast<int>(audio.size()) / 2 + onsets[0] -
                         static_cast<int>(0.35 * kSampleRate);
        const int before = f.run_phrase(audio, 256, false, pitches, onsets, half);
        f.descriptor->deactivate(f.instance);
        f.descriptor->activate(f.instance);
        const int after = f.run_phrase(audio, 256, false, pitches, onsets);
        CHECK_MSG(before + after >= static_cast<int>(pitches.size()),
                  "a deactivate/activate cycle must leave the plugin working");
        std::printf("lifecycle: detected %d before, %d after the cycle\n", before, after);
    }

    if (failures == 0)
        std::printf("test_lv2_wrapper: OK\n");
    else
        std::printf("test_lv2_wrapper: %d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
