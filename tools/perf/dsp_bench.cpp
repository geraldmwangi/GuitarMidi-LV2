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
 * dsp_bench: the audio thread's own pipeline work, without TensorFlow.
 *
 * This is the harness that runs on an embedded-class board (or an arm64 CI
 * runner): it compiles the real filter bank and drives it the way
 * FretBoard::process() does - hop-aligned chunks, the hop's 148 KiB frame
 * written in place into the inference queue slot, one publish per hop - and a
 * worker thread consuming those frames the way ModelInferencer's worker does
 * (it spins by default because this bench is unpaced and a sleeping worker
 * cannot wake fast enough to drain; --worker-sleep reproduces the plugin's
 * sleeping worker). No model is loaded, so the target builds in seconds and
 * the timer is not competing with XNNPACK's pool for its own noise; add
 * --worker-us to emulate a model of a known cost when the back-pressure
 * behaviour matters.
 *
 * What it reports is the audio thread's deadline cost per host block, in CPU
 * time (excludes preemption) and wall time (the deadline the host enforces),
 * plus the per-hop cost and how often the queue refused a frame. It is
 * intended to be compared against another build of itself, not against an
 * absolute number: tools/perf/run_ab.py runs both builds on the same machine
 * and reports the ratio.
 *
 * Usage:
 *   dsp_bench [--block N] [--hops N] [--warmup-hops N] [--ftz|--no-ftz]
 *             [--worker-us US] [--json FILE] [--budget-fraction F]
 */
#include "perf_common.hpp"

#include <guitarmidi/butterworth.hpp>
#include <guitarmidi/config.hpp>
#include <guitarmidi/denormals.hpp>
#include <guitarmidi/filterbank.hpp>
#include <guitarmidi/fretboardrepresentation.hpp>
#include <guitarmidi/ringbuffer.hpp>

#include <atomic>
#include <thread>
#include <vector>

namespace
{
constexpr std::size_t kFrameStride =
    static_cast<std::size_t>(NUM_NOTES) * NUM_HARMONICS * BUFFER_SIZE;

struct Options
{
    int block = BUFFER_SIZE;
    int hops = 50000;
    int warmupHops = 8000;
    bool flushToZero = true;
    bool pin = true;
    bool workerSleep = false;
    double primerMs = 300.0;
    double workerUs = 0.0;
    double budgetFraction = 0.0;
    double burstPeriod = 0.4;
    std::string json;
};

int usage(const char *program)
{
    std::fprintf(stderr,
                 "usage: %s [--block N] [--hops N] [--warmup-hops N] [--ftz|--no-ftz]\n"
                 "          [--worker-us US] [--json FILE] [--budget-fraction F]\n"
                 "          [--pin|--no-pin] [--primer-ms MS]\n"
                 "  --block N            host block size in frames (default %d)\n"
                 "  --hops N             analysis hops to time, after warm-up (default 50000)\n"
                 "  --warmup-hops N      hops to discard before timing (default 8000)\n"
                 "  --ftz / --no-ftz     flush-to-zero on the measured thread (default on,\n"
                 "                       as FretBoard::process() sets it)\n"
                 "  --worker-us US       microseconds of fake model work per hop (default 0:\n"
                 "                       the worker only copies the frame, as the real one does)\n"
                 "  --budget-fraction F  fail when the mean block CPU time exceeds F of the\n"
                 "                       block period\n"
                 "  --pin / --no-pin     pin audio thread and worker to two CPUs (default on;\n"
                 "                       keeps a shared runner from packing both onto one core)\n"
                 "  --worker-sleep       let the worker sleep on the queue (the running plugin);\n"
                 "                       default is to spin, because this bench runs unpaced and\n"
                 "                       a sleeping worker cannot wake fast enough to keep up\n"
                 "  --primer-ms MS       busy time before measuring, to settle the CPU clock\n"
                 "  --json FILE          write the machine-readable report (default: stdout\n"
                 "                       is human-readable only)\n",
                 program, BUFFER_SIZE);
    return 2;
}

/*
 * The inference worker of the real pipeline: it sleeps on an atomic until the
 * producer publishes a frame, then pops it (a copy into the interpreter's
 * input tensor) and, optionally, spends a known amount of time "running the
 * model". Keeping the consumer real means the producer's queue operations and
 * its refusals are the ones the plugin performs.
 */
void workerLoop(GuitarMidi::SpscRingBuffer<kFrameStride> &queue, std::atomic<bool> &stop,
                std::atomic<uint32_t> &wake, std::atomic<uint64_t> &consumed,
                std::vector<float> &tensor, double workerUs, int workerCpu, bool sleep)
{
    perf::pinThisThread(workerCpu);
    uint32_t seen = 0;
    for (;;)
    {
        if (sleep)
        {
            wake.wait(seen, std::memory_order_acquire);
            seen = wake.load(std::memory_order_acquire);
        }
        else
        {
            // The bench runs unpaced, i.e. much faster than real time, so a
            // sleeping worker would be woken too late and the bounded queue
            // would refuse frames. Spinning keeps the consumer ahead; the
            // measured thread is still the producer.
            uint32_t current = wake.load(std::memory_order_acquire);
            while (current == seen && !stop.load(std::memory_order_relaxed))
                current = wake.load(std::memory_order_acquire);
            seen = current;
        }
        uint64_t stamp = 0;
        while (queue.pop(tensor.data(), stamp))
            consumed.fetch_add(1, std::memory_order_relaxed);
        if (stop.load(std::memory_order_acquire))
        {
            // Drain whatever was published after the last wake-up, then leave.
            while (queue.pop(tensor.data(), stamp))
                consumed.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (workerUs > 0.0)
            perf::spinUs(workerUs);
    }
}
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
        if (arg == "--block")
        {
            const char *value = next();
            options.block = value != nullptr ? std::atoi(value) : 0;
        }
        else if (arg == "--hops")
        {
            const char *value = next();
            options.hops = value != nullptr ? std::atoi(value) : 0;
        }
        else if (arg == "--warmup-hops")
        {
            const char *value = next();
            options.warmupHops = value != nullptr ? std::atoi(value) : 0;
        }
        else if (arg == "--ftz")
            options.flushToZero = true;
        else if (arg == "--no-ftz")
            options.flushToZero = false;
        else if (arg == "--pin")
            options.pin = true;
        else if (arg == "--no-pin")
            options.pin = false;
        else if (arg == "--worker-sleep")
            options.workerSleep = true;
        else if (arg == "--primer-ms")
        {
            const char *value = next();
            options.primerMs = value != nullptr ? std::atof(value) : -1.0;
        }
        else if (arg == "--worker-us")
        {
            const char *value = next();
            options.workerUs = value != nullptr ? std::atof(value) : -1.0;
        }
        else if (arg == "--budget-fraction")
        {
            const char *value = next();
            options.budgetFraction = value != nullptr ? std::atof(value) : -1.0;
        }
        else if (arg == "--json")
        {
            const char *value = next();
            options.json = value != nullptr ? value : "";
        }
        else
            return usage(argv[0]);
    }
    if (options.block < 1 || options.hops < 1 || options.warmupHops < 0 || options.workerUs < 0.0 ||
        options.primerMs < 0.0)
        return usage(argv[0]);
    if (options.flushToZero)
        GuitarMidi::enableFlushToZero();

    int audioCpu = -1;
    int workerCpu = -1;
    if (options.pin)
    {
        const std::vector<int> cpus = perf::pickCpus(2);
        audioCpu = cpus[0];
        workerCpu = cpus[1];
        perf::pinThisThread(audioCpu);
    }

    // The queue capacity the running pipeline derives from the block size:
    // one process() call queues a whole block of hops back to back, plus the
    // worker slack RING_BUFFER_SIZE.
    const std::size_t minSlots =
        static_cast<std::size_t>((options.block + BUFFER_SIZE - 1) / BUFFER_SIZE) +
        static_cast<std::size_t>(RING_BUFFER_SIZE);

    GuitarMidi::FretBoardRepresentation representation;
    const auto filters = representation.get_filterrepresentations();

    const int totalHops = options.hops + options.warmupHops;
    int totalSamples = totalHops * BUFFER_SIZE;
    // Keep the run a whole number of blocks so every block has the same size.
    totalSamples = ((totalSamples + options.block - 1) / options.block) * options.block;

    std::vector<float> signal(static_cast<std::size_t>(totalSamples));
    perf::fillBursts(signal, options.burstPeriod, NATIVE_SAMPLERATE);

    float gainDb = 0.0f;
    GuitarMidi::FilterBank bank;
    bank.setup(filters, NATIVE_SAMPLERATE, options.block);
    bank.setGain(&gainDb);
    bank.setInput(signal.data());

    GuitarMidi::SpscRingBuffer<kFrameStride> queue(minSlots);
    std::vector<float> tensor(kFrameStride);
    std::atomic<bool> stop{false};
    std::atomic<uint32_t> wake{0};
    std::atomic<uint64_t> consumed{0};
    std::thread worker(workerLoop, std::ref(queue), std::ref(stop), std::ref(wake),
                       std::ref(consumed), std::ref(tensor), options.workerUs, workerCpu,
                       options.workerSleep);

    // Settle the CPU clock before timing: a governor that ramps on demand
    // makes the first tenth of a second of every process look 50 % faster.
    if (options.primerMs > 0.0)
        perf::spinUs(options.primerMs * 1000.0);

    std::vector<double> blockCpuUs;
    std::vector<double> blockWallUs;
    std::vector<double> hopCpuUs;
    blockCpuUs.reserve(static_cast<std::size_t>(totalSamples / options.block));
    blockWallUs.reserve(blockCpuUs.capacity());
    hopCpuUs.reserve(static_cast<std::size_t>(totalHops));

    uint64_t hopsPublished = 0;
    uint64_t hopsRefused = 0;
    float *currentSlot = nullptr;

    const int blocks = totalSamples / options.block;
    int doneSamples = 0;
    int hopIndex = 0;
    double hopAccumUs = 0.0;
    for (int b = 0; b < blocks; ++b)
    {
        const int offset = b * options.block;
        int done = 0;
        const double cpuBegin = perf::threadCpuUs();
        const auto wallBegin = perf::Clock::now();

        while (done < options.block)
        {
            const int fill = (offset + done) % BUFFER_SIZE;
            int n = std::min(options.block - done, BUFFER_SIZE - fill);
            if (doneSamples + n > totalSamples)
                n = totalSamples - doneSamples;

            if (fill == 0)
            {
                // Same path as FretBoard::beginFrame(): lease the queue slot
                // the filter bank will write the hop into.
                currentSlot = queue.slot_for_write();
                bank.setOutputFrame(currentSlot);
            }

            const double chunkBegin = perf::threadCpuUs();
            bank.process(n, offset + done);
            hopAccumUs += perf::threadCpuUs() - chunkBegin;

            done += n;
            doneSamples += n;
            if (fill + n == BUFFER_SIZE)
            {
                // Touch the window the way analysisFrame()/the publish does.
                (void)bank.analysisFrame();
                if (currentSlot != nullptr)
                {
                    queue.publish(static_cast<uint64_t>(hopIndex));
                    wake.fetch_add(1, std::memory_order_release);
                    wake.notify_one();
                    ++hopsPublished;
                }
                else
                {
                    ++hopsRefused;
                }
                currentSlot = nullptr;
                if (hopIndex >= options.warmupHops)
                    hopCpuUs.push_back(hopAccumUs);
                hopAccumUs = 0.0;
                ++hopIndex;
            }
        }

        const double cpuUs = perf::threadCpuUs() - cpuBegin;
        const double wallUs = perf::wallUs(wallBegin, perf::Clock::now());
        if (b >= options.warmupHops * BUFFER_SIZE / options.block)
        {
            blockCpuUs.push_back(cpuUs);
            blockWallUs.push_back(wallUs);
        }
    }

    stop.store(true, std::memory_order_release);
    wake.fetch_add(1, std::memory_order_release);
    wake.notify_one();
    worker.join();

    const perf::Distribution blockCpu = perf::distribution(blockCpuUs);
    const perf::Distribution blockWall = perf::distribution(blockWallUs);
    const perf::Distribution hopCpu = perf::distribution(hopCpuUs);
    const double blockPeriodUs = 1e6 * static_cast<double>(options.block) / NATIVE_SAMPLERATE;
    const double deadlineFraction = blockPeriodUs > 0.0 ? blockCpu.mean / blockPeriodUs : 0.0;
    const double hopPeriodUs = 1e6 * static_cast<double>(BUFFER_SIZE) / NATIVE_SAMPLERATE;

    std::printf("dsp_bench: block %d hops %d warmup %d ftz %s worker-us %.0f\n", options.block,
                options.hops, options.warmupHops, options.flushToZero ? "on" : "off",
                options.workerUs);
    std::printf("  placement: %s (audio cpu %d, worker cpu %d), primer %.0f ms, worker %s\n",
                options.pin ? "pinned" : "unpinned", audioCpu, workerCpu, options.primerMs,
                options.workerSleep ? "sleeping" : "spinning");
    std::printf("  block cpu  mean %.2f us  p50 %.2f  p99 %.2f  max %.2f  (%.1f%% of %.2f us)\n",
                blockCpu.mean, blockCpu.p50, blockCpu.p99, blockCpu.max, 100.0 * deadlineFraction,
                blockPeriodUs);
    std::printf("  block wall mean %.2f us  p50 %.2f  p99 %.2f  max %.2f\n", blockWall.mean,
                blockWall.p50, blockWall.p99, blockWall.max);
    std::printf("  hop cpu    mean %.2f us  p50 %.2f  p99 %.2f  (hop period %.2f us)\n",
                hopCpu.mean, hopCpu.p50, hopCpu.p99, hopPeriodUs);
    std::printf("  published %llu hops, %llu refused, worker consumed %llu\n",
                static_cast<unsigned long long>(hopsPublished),
                static_cast<unsigned long long>(hopsRefused),
                static_cast<unsigned long long>(consumed.load()));

    perf::JsonWriter json;
    json.value("schema", static_cast<long long>(1));
    json.value("bench", std::string("dsp"));
    json.value("block", static_cast<long long>(options.block));
    json.value("hops", static_cast<long long>(options.hops));
    json.value("warmup_hops", static_cast<long long>(options.warmupHops));
    json.value("flush_to_zero", options.flushToZero);
    json.value("pinned", options.pin);
    json.value("audio_cpu", static_cast<long long>(audioCpu));
    json.value("worker_cpu", static_cast<long long>(workerCpu));
    json.value("primer_ms", options.primerMs, 1);
    json.value("worker_us", options.workerUs, 1);
    json.value("worker_sleep", options.workerSleep);
    json.value("block_period_us", blockPeriodUs, 4);
    json.value("hop_period_us", hopPeriodUs, 4);
    json.distribution("block_cpu_us", blockCpu);
    json.distribution("block_wall_us", blockWall);
    json.distribution("hop_cpu_us", hopCpu);
    json.value("deadline_fraction", deadlineFraction, 6);
    json.value("hops_published", static_cast<long long>(hopsPublished));
    json.value("hops_refused", static_cast<long long>(hopsRefused));
    json.value("worker_frames", static_cast<long long>(consumed.load()));
    json.value("cpu_clock", perf::cpuClockAvailable());
    json.value("cpu_model", perf::cpuModel());
    json.value("machine", perf::unameMachine());
    json.value("compiler", perf::compilerString());
    json.value("hardware_threads", static_cast<long long>(std::thread::hardware_concurrency()));

    if (!options.json.empty())
    {
        if (!perf::writeFile(options.json, json.str()))
        {
            std::fprintf(stderr, "dsp_bench: cannot write %s\n", options.json.c_str());
            return 3;
        }
    }

    if (options.budgetFraction > 0.0 && deadlineFraction > options.budgetFraction)
    {
        std::printf("  FAIL: mean block CPU %.2f us is above %.0f%% of the %.2f us block period\n",
                    blockCpu.mean, 100.0 * options.budgetFraction, blockPeriodUs);
        return 1;
    }
    return 0;
}
