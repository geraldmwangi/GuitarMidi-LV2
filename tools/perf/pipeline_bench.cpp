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
 * You should have received a copy of the GNU Lesser General Public
 * License along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301
 * USA
 */
/*
 * pipeline_bench: the whole plugin pipeline, through the public FretBoardAPI.
 *
 * This is the end-to-end harness: it initializes the real board with the model
 * that ships in the tree, feeds a deterministic phrase at a real-time pace,
 * and times the audio thread's process() call while the inference worker is
 * live. It reports CPU time per block (the regression signal: it excludes
 * preemption so a noisy runner does not swamp the comparison), wall time per
 * block (the deadline), the share of the block period the audio thread uses,
 * and the worker's own inference time and drop/late counters.
 *
 * It needs TensorFlow because the board owns a TFLite interpreter; dsp_bench
 * is the TensorFlow-free harness for the audio-thread kernel and runs on
 * embedded boards / arm64 CI. Use pipeline_bench on x86 CI, dsp_bench for the
 * architecture-specific part.
 *
 * Usage:
 *   pipeline_bench --model DIR [--block N] [--seconds S] [--warmup S]
 *                  [--paced 0|1] [--json FILE] [--gain-db DB]
 */
#include "perf_common.hpp"

#include <guitarmidi/common.hpp>
#include <guitarmidi/fretboard_api.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace
{
struct Options
{
    std::string model;
    std::string json;
    int block = BUFFER_SIZE;
    int sampleRate = NATIVE_SAMPLERATE;
    double seconds = 6.0;
    double warmup = 2.0;
    bool paced = true;
    bool busyPace = false;
    bool pin = false;
    double primerMs = 300.0;
    double gainDb = 20.0;
    double expressivityDb = 7.0;
    double smoothing = 0.3;
    double onsetThreshold = 0.80;
    double offsetThreshold = 0.10;
    double onsetLevelDb = -66.0;
    double offsetLevelDb = -66.0;
};

int usage(const char *program)
{
    std::fprintf(stderr,
                 "usage: %s --model DIR [--block N] [--seconds S] [--warmup S]\n"
                 "          [--paced 0|1] [--gain-db DB] [--json FILE]\n"
                 "          [--pin] [--primer-ms MS]\n"
                 "  --model DIR      directory containing guitarmidi.tflite (required)\n"
                 "  --block N        host block size in frames (default %d)\n"
                 "  --seconds S      measured audio length (default 6)\n"
                 "  --warmup S       audio discarded before timing (default 2)\n"
                 "  --paced 0|1      sleep to the host's block clock (default 1); 0 renders\n"
                 "                   as fast as possible, which changes the pipeline's state\n"
                 "  --busy-pace      spin to the block clock instead of sleeping: keeps the\n"
                 "                   core at its full clock, at the cost of a busy core\n"
                 "  --gain-db DB     input gain (default 20)\n"
                 "  --pin            pin the audio thread to one CPU after the interpreter\n"
                 "                   is built (default off: XNNPACK wants the cores)\n"
                 "  --primer-ms MS   busy time before measuring, to settle the CPU clock\n"
                 "  --json FILE      write the machine-readable report\n",
                 program, BUFFER_SIZE);
    return 2;
}

struct CountOutput : GuitarMidiOutput
{
    uint64_t events = 0;
    uint64_t noteOns = 0;
    void initializeSequence() override {}
    void finalizeSequence() override {}
    void sendMidiMessage(uint8_t midinote[3], int64_t) override
    {
        ++events;
        if (midinote[2] > 0)
            ++noteOns;
    }
};
} // namespace

int main(int argc, char **argv)
{
    Options options;
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        const auto next = [&]() -> const char *
        {
            if (i + 1 >= argc)
                return nullptr;
            return argv[++i];
        };
        if (arg == "--model")
        {
            const char *value = next();
            options.model = value != nullptr ? value : "";
        }
        else if (arg == "--block")
        {
            const char *value = next();
            options.block = value != nullptr ? std::atoi(value) : 0;
        }
        else if (arg == "--seconds")
        {
            const char *value = next();
            options.seconds = value != nullptr ? std::atof(value) : 0.0;
        }
        else if (arg == "--warmup")
        {
            const char *value = next();
            options.warmup = value != nullptr ? std::atof(value) : -1.0;
        }
        else if (arg == "--paced")
        {
            const char *value = next();
            options.paced = value != nullptr && std::atoi(value) != 0;
        }
        else if (arg == "--gain-db")
        {
            const char *value = next();
            options.gainDb = value != nullptr ? std::atof(value) : 0.0;
        }
        else if (arg == "--busy-pace")
            options.busyPace = true;
        else if (arg == "--pin")
            options.pin = true;
        else if (arg == "--primer-ms")
        {
            const char *value = next();
            options.primerMs = value != nullptr ? std::atof(value) : -1.0;
        }
        else if (arg == "--json")
        {
            const char *value = next();
            options.json = value != nullptr ? value : "";
        }
        else
            return usage(argv[0]);
    }
    if (options.model.empty() || options.block < 1 || options.seconds <= 0.0 || options.warmup < 0.0 ||
        options.primerMs < 0.0)
        return usage(argv[0]);

    // Warm-up plus the measured window plus the decaying tail of the last
    // pluck, so the measured section is not dominated by the phrase start.
    const bool canReserveCore = perf::allowedCpus().size() > 1;
    const bool pinAudioThread = options.pin && canReserveCore;
    const bool busyPace = options.busyPace && canReserveCore;
    const double totalSeconds = options.warmup + options.seconds + 0.5;
    const int totalSamples = static_cast<int>(totalSeconds * options.sampleRate);
    std::vector<float> audio(static_cast<std::size_t>(totalSamples), 0.0f);

    const int scale[] = {40, 45, 50, 55, 59, 64, 43, 48};
    const double noteSpacing = 0.75;
    const int noteCount = static_cast<int>(totalSeconds / noteSpacing);
    for (int i = 0; i < noteCount; ++i)
    {
        const int start = static_cast<int>((0.3 + i * noteSpacing) * options.sampleRate);
        if (start >= totalSamples)
            break;
        perf::addPluck(audio, start, scale[i % 8], options.sampleRate, 0.25);
    }

    float gain = static_cast<float>(options.gainDb);
    float expressivity = static_cast<float>(options.expressivityDb);
    float smoothing = static_cast<float>(options.smoothing);
    float smoothingOffset = static_cast<float>(options.smoothing);
    float onsetThreshold = static_cast<float>(options.onsetThreshold);
    float offsetThreshold = static_cast<float>(options.offsetThreshold);
    float onsetLevel = static_cast<float>(options.onsetLevelDb);
    float offsetLevel = static_cast<float>(options.offsetLevelDb);

    // creatFretBoard takes ownership of the MIDI output.
    auto *output = new CountOutput();
    FretBoardAPI *board = creatFretBoard(output);
    if (board == nullptr)
    {
        std::fprintf(stderr, "pipeline_bench: creatFretBoard failed\n");
        return 3;
    }
    board->setGain(&gain);
    board->setExpressivity(&expressivity);
    board->setSmoothing(&smoothing);
    board->setSmoothingOffset(&smoothingOffset);
    board->setOnsetThreshold(&onsetThreshold);
    board->setOffsetThreshold(&offsetThreshold);
    board->setOnsetEnergyThreshold(&onsetLevel);
    board->setOffsetEnergyThreshold(&offsetLevel);
    // The default back-pressure policy (0: drop a frame rather than wait on
    // the audio thread) is what the real-time plugin uses; the bench does not
    // change it.

    // Reserve one CPU for the audio thread before the interpreter is built:
    // XNNPACK's pool threads inherit the affinity of the thread that creates
    // them, so they are kept off the audio CPU, and the audio thread then
    // moves onto it. Without this a shared runner sometimes puts a pool thread
    // on the audio core's SMT sibling and doubles the measured block time.
    int audioCpu = -1;
    if (pinAudioThread)
    {
        const std::vector<int> allowed = perf::allowedCpus();
        // The highest CPU is less likely to be the one the OS parks its
        // housekeeping on; the whole physical core is then kept off-limits to
        // the inference pool so the audio thread cannot end up sharing an SMT
        // sibling with a model thread.
        audioCpu = allowed.front();
        const std::vector<int> others = perf::allowedCpusExceptAny(perf::siblingsOf(audioCpu));
        if (!others.empty())
            perf::pinThisThreadTo(others);
    }

    if (!board->initialize(options.model, options.sampleRate, options.block))
    {
        std::fprintf(stderr, "pipeline_bench: initialization failed (model: %s)\n",
                     options.model.c_str());
        delete board;
        return 3;
    }
    if (pinAudioThread)
        perf::pinThisThread(audioCpu);

    const int blocks = totalSamples / options.block;
    const int warmupBlocks = static_cast<int>(options.warmup * options.sampleRate / options.block);
    const double periodUs = 1e6 * static_cast<double>(options.block) / options.sampleRate;

    if (options.primerMs > 0.0)
        perf::spinUs(options.primerMs * 1000.0);

    std::vector<double> blockCpuUs;
    std::vector<double> blockWallUs;
    blockCpuUs.reserve(static_cast<std::size_t>(std::max(0, blocks - warmupBlocks)));
    blockWallUs.reserve(blockCpuUs.capacity());

    std::vector<float> block(static_cast<std::size_t>(options.block), 0.0f);
    const auto startTime = perf::Clock::now();
    for (int b = 0; b < blocks; ++b)
    {
        const int offset = b * options.block;
        const int n = std::min(options.block, totalSamples - offset);
        std::memset(block.data(), 0, static_cast<std::size_t>(n) * sizeof(float));
        std::memcpy(block.data(), audio.data() + offset, static_cast<std::size_t>(n) * sizeof(float));

        if (options.paced)
        {
            const auto due = startTime + std::chrono::duration_cast<perf::Clock::duration>(
                                             std::chrono::duration<double>(static_cast<double>(offset) /
                                                                           options.sampleRate));
            if (busyPace)
            {
                while (perf::Clock::now() < due)
                {
                }
            }
            else
            {
                std::this_thread::sleep_until(due);
            }
        }

        const double cpuBegin = perf::threadCpuUs();
        const auto wallBegin = perf::Clock::now();
        board->setAudioInput(block.data());
        board->process(n);
        const double cpuUs = perf::threadCpuUs() - cpuBegin;
        const double wallUs = perf::wallUs(wallBegin, perf::Clock::now());

        if (b >= warmupBlocks)
        {
            blockCpuUs.push_back(cpuUs);
            blockWallUs.push_back(wallUs);
        }
    }

    const GuitarMidi::NoteInferenceStats stats = board->getInferenceStats();
    board->finalize();
    const uint64_t events = output->events;
    const uint64_t noteOns = output->noteOns;
    delete board; // also deletes the output

    const perf::Distribution blockCpu = perf::distribution(blockCpuUs);
    const perf::Distribution blockWall = perf::distribution(blockWallUs);
    const double rtFraction = periodUs > 0.0 ? blockWall.mean / periodUs : 0.0;
    const double cpuFraction = periodUs > 0.0 ? blockCpu.mean / periodUs : 0.0;
    const double hops = static_cast<double>(stats.hopsProcessed);
    const double latePerHop = hops > 0.0 ? static_cast<double>(stats.late) / hops : 0.0;
    const double dropsPerHop =
        hops > 0.0 ? static_cast<double>(stats.inputDropped + stats.outputDropped) / hops : 0.0;

    std::printf("pipeline_bench: block %d seconds %.1f warmup %.1f paced %d\n", options.block,
                options.seconds, options.warmup, options.paced ? 1 : 0);
    std::printf("  placement: %s (audio cpu %d), primer %.0f ms, pace %s\n",
                pinAudioThread ? "pinned" : "unpinned", audioCpu, options.primerMs,
                busyPace ? "busy" : "sleep");
    std::printf("  block cpu  mean %.2f us  p50 %.2f  p99 %.2f  max %.2f  (%.1f%% of %.2f us)\n",
                blockCpu.mean, blockCpu.p50, blockCpu.p99, blockCpu.max, 100.0 * cpuFraction,
                periodUs);
    std::printf("  block wall mean %.2f us  p50 %.2f  p99 %.2f  max %.2f  (%.1f%% of period)\n",
                blockWall.mean, blockWall.p50, blockWall.p99, blockWall.max, 100.0 * rtFraction);
    std::printf("  inference  mean %.2f ms  max %.2f ms  hops %llu  late %llu  drops %llu/%llu\n",
                stats.meanInferenceMs, stats.maxInferenceMs,
                static_cast<unsigned long long>(stats.hopsProcessed),
                static_cast<unsigned long long>(stats.late),
                static_cast<unsigned long long>(stats.inputDropped),
                static_cast<unsigned long long>(stats.outputDropped));
    std::printf("  midi events %llu (note-ons %llu)\n", static_cast<unsigned long long>(events),
                static_cast<unsigned long long>(noteOns));

    perf::JsonWriter json;
    json.value("schema", static_cast<long long>(1));
    json.value("bench", std::string("pipeline"));
    json.value("block", static_cast<long long>(options.block));
    json.value("sample_rate", static_cast<long long>(options.sampleRate));
    json.value("seconds", options.seconds, 2);
    json.value("warmup", options.warmup, 2);
    json.value("paced", options.paced);
    json.value("busy_pace", busyPace);
    json.value("pinned", pinAudioThread);
    json.value("audio_cpu", static_cast<long long>(audioCpu));
    json.value("primer_ms", options.primerMs, 1);
    json.value("gain_db", options.gainDb, 2);
    json.value("block_period_us", periodUs, 4);
    json.distribution("block_cpu_us", blockCpu);
    json.distribution("block_wall_us", blockWall);
    json.value("cpu_fraction", cpuFraction, 6);
    json.value("rt_fraction", rtFraction, 6);
    json.value("inference_ms_mean", stats.meanInferenceMs, 4);
    json.value("inference_ms_max", stats.maxInferenceMs, 4);
    json.value("hops_processed", static_cast<long long>(stats.hopsProcessed));
    json.value("input_dropped", static_cast<long long>(stats.inputDropped));
    json.value("output_dropped", static_cast<long long>(stats.outputDropped));
    json.value("stream_gaps", static_cast<long long>(stats.streamGaps));
    json.value("late", static_cast<long long>(stats.late));
    json.value("late_per_hop", latePerHop, 6);
    json.value("drops_per_hop", dropsPerHop, 6);
    json.value("flushes", static_cast<long long>(stats.flushes));
    json.value("invoke_failures", static_cast<long long>(stats.invokeFailures));
    json.value("note_ons", static_cast<long long>(stats.noteOns));
    json.value("midi_events", static_cast<long long>(events));
    json.value("cpu_clock", perf::cpuClockAvailable());
    json.value("cpu_model", perf::cpuModel());
    json.value("machine", perf::unameMachine());
    json.value("compiler", perf::compilerString());
    json.value("hardware_threads", static_cast<long long>(std::thread::hardware_concurrency()));

    if (!options.json.empty() && !perf::writeFile(options.json, json.str()))
    {
        std::fprintf(stderr, "pipeline_bench: cannot write %s\n", options.json.c_str());
        return 3;
    }
    return 0;
}
