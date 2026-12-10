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
 * Shared measurement plumbing for the performance harnesses.
 *
 * The harnesses are deliberately small and depend only on interfaces that
 * predate them (`FretBoardAPI`, `FilterBank`, `SpscRingBuffer`) so the same
 * source can be compiled into an older revision to produce a baseline. That
 * is what makes the numbers commit-independent: the CI job copies this
 * directory into both trees and builds it there, so the baseline and the pull
 * request are measured by identical code on the same machine, and the result
 * is reported as a ratio instead of against a number baked into the workflow.
 */
#pragma once

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#include <sys/utsname.h>
#include <time.h>

#include <fstream>
#endif

namespace perf
{
using Clock = std::chrono::steady_clock;

/** Wall-clock microseconds between two steady-clock samples. */
inline double wallUs(Clock::time_point begin, Clock::time_point end)
{
    return std::chrono::duration<double, std::micro>(end - begin).count();
}

/**
 * CPU microseconds consumed by the calling thread so far.
 *
 * This is the primary regression signal: it excludes time the thread spent
 * descheduled, so a noisy shared runner (a co-tenant, a hypervisor steal)
 * moves both sides of an A/B comparison equally instead of adding a random
 * constant to the tail. Wall time is still measured, because the deadline the
 * audio thread has to meet is wall time.
 */
inline double threadCpuUs()
{
#ifdef __linux__
    timespec ts{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0)
        return static_cast<double>(ts.tv_sec) * 1e6 + static_cast<double>(ts.tv_nsec) / 1e3;
#endif
    return 0.0;
}

inline bool cpuClockAvailable()
{
#ifdef __linux__
    timespec ts{};
    return clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0;
#else
    return false;
#endif
}

struct Distribution
{
    double mean = 0.0;
    double p50 = 0.0;
    double p90 = 0.0;
    double p99 = 0.0;
    double max = 0.0;
    double min = 0.0;
    double sd = 0.0;
    std::size_t count = 0;
};

/** Nearest-rank percentile over a copy of the samples. */
inline double percentile(std::vector<double> sorted, double fraction)
{
    if (sorted.empty())
        return 0.0;
    std::sort(sorted.begin(), sorted.end());
    if (fraction <= 0.0)
        return sorted.front();
    const double rank = std::ceil(fraction * static_cast<double>(sorted.size()));
    std::size_t index = static_cast<std::size_t>(rank) - 1;
    if (index >= sorted.size())
        index = sorted.size() - 1;
    return sorted[index];
}

/** Summarises a set of per-block or per-hop samples. */
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
// GCC 14/15 emit a false -Wfree-nonheap-object for the vector copy that
// percentile() sorts; the storage is the vector's own.
#pragma GCC diagnostic ignored "-Wfree-nonheap-object"
#endif
inline Distribution distribution(std::vector<double> samples)
{
    Distribution d;
    d.count = samples.size();
    if (samples.empty())
        return d;
    double sum = 0.0;
    for (double value : samples)
        sum += value;
    d.mean = sum / static_cast<double>(samples.size());
    double variance = 0.0;
    for (double value : samples)
        variance += (value - d.mean) * (value - d.mean);
    d.sd = std::sqrt(variance / static_cast<double>(samples.size()));
    d.min = *std::min_element(samples.begin(), samples.end());
    d.max = *std::max_element(samples.begin(), samples.end());
    d.p50 = percentile(samples, 0.50);
    d.p90 = percentile(samples, 0.90);
    d.p99 = percentile(samples, 0.99);
    return d;
}
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

/* ------------------------------------------------------------------------- */
/* CPU placement                                                             */
/* ------------------------------------------------------------------------- */

#ifdef __linux__
/** The CPUs this process is allowed to run on, ascending. */
inline std::vector<int> allowedCpus()
{
    std::vector<int> cpus;
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof(set), &set) == 0)
    {
        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu)
            if (CPU_ISSET(cpu, &set))
                cpus.push_back(cpu);
    }
    if (cpus.empty())
        cpus.push_back(0);
    return cpus;
}

/** Reads the physical core id of a CPU, or -1 when sysfs does not say. */
inline int coreIdOf(int cpu)
{
    std::ifstream file("/sys/devices/system/cpu/cpu" + std::to_string(cpu) +
                       "/topology/core_id");
    int core = -1;
    if (file >> core)
        return core;
    return -1;
}

/**
 * Picks `count` CPUs from the allowed set, preferring distinct physical
 * cores: the DSP bench runs the audio thread and the inference worker on two
 * of them, and letting the scheduler put both on one core's SMT siblings
 * turns the measurement into a coin toss between two very different results.
 */
inline std::vector<int> pickCpus(std::size_t count)
{
    const std::vector<int> allowed = allowedCpus();
    std::vector<int> chosen;
    for (int cpu : allowed)
    {
        if (chosen.size() >= count)
            break;
        bool distinct = true;
        for (int existing : chosen)
        {
            const int a = coreIdOf(cpu);
            const int b = coreIdOf(existing);
            if (a >= 0 && b >= 0 && a == b)
                distinct = false;
        }
        if (distinct)
            chosen.push_back(cpu);
    }
    while (chosen.size() < count)
        chosen.push_back(chosen.empty() ? allowed.front() : chosen.back());
    return chosen;
}

/** Pins the calling thread; a no-op when the platform cannot, or cpu < 0. */
inline bool pinThisThread(int cpu)
{
    if (cpu < 0)
        return false;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0;
}

/** Pins the calling thread to an explicit set (used to reserve a CPU). */
inline bool pinThisThreadTo(const std::vector<int> &cpus)
{
    if (cpus.empty())
        return false;
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int cpu : cpus)
        if (cpu >= 0)
            CPU_SET(cpu, &set);
    return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0;
}

/** Every allowed CPU except `excluded`; empty when nothing would remain. */
inline std::vector<int> allowedCpusExcept(int excluded)
{
    std::vector<int> result;
    for (int cpu : allowedCpus())
        if (cpu != excluded)
            result.push_back(cpu);
    return result;
}

/** The CPUs sharing a physical core with `cpu` (itself included). */
inline std::vector<int> siblingsOf(int cpu)
{
    std::vector<int> result{cpu};
    std::string text;
    std::ifstream file("/sys/devices/system/cpu/cpu" + std::to_string(cpu) +
                       "/topology/thread_siblings_list");
    if (!(file >> text))
        return result;
    std::vector<int> parsed;
    std::size_t start = 0;
    while (start <= text.size())
    {
        const std::size_t comma = text.find(',', start);
        const std::string token =
            text.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        const std::size_t dash = token.find('-');
        if (dash == std::string::npos)
        {
            parsed.push_back(std::atoi(token.c_str()));
        }
        else
        {
            const int first = std::atoi(token.substr(0, dash).c_str());
            const int last = std::atoi(token.substr(dash + 1).c_str());
            for (int value = first; value <= last; ++value)
                parsed.push_back(value);
        }
        if (comma == std::string::npos)
            break;
        start = comma + 1;
    }
    for (int value : parsed)
        if (value != cpu && std::find(result.begin(), result.end(), value) == result.end())
            result.push_back(value);
    return result;
}

/** Every allowed CPU not in `excluded`. */
inline std::vector<int> allowedCpusExceptAny(const std::vector<int> &excluded)
{
    std::vector<int> result;
    for (int cpu : allowedCpus())
        if (std::find(excluded.begin(), excluded.end(), cpu) == excluded.end())
            result.push_back(cpu);
    return result;
}
#else
inline std::vector<int> allowedCpus() { return {0}; }
inline std::vector<int> pickCpus(std::size_t count) { return std::vector<int>(count, 0); }
inline bool pinThisThread(int) { return false; }
inline bool pinThisThreadTo(const std::vector<int> &) { return false; }
inline std::vector<int> allowedCpusExcept(int) { return {0}; }
inline std::vector<int> siblingsOf(int cpu) { return {cpu}; }
inline std::vector<int> allowedCpusExceptAny(const std::vector<int> &cpus) { return cpus; }
#endif

/* ------------------------------------------------------------------------- */
/* Environment                                                               */
/* ------------------------------------------------------------------------- */

inline std::string unameMachine()
{
#ifdef __linux__
    utsname info{};
    if (uname(&info) == 0)
        return std::string(info.machine) + " " + info.sysname + " " + info.release;
#endif
    return "unknown";
}

/** The CPU model string, best effort (x86 "model name", arm "Model"/"CPU part"). */
inline std::string cpuModel()
{
    std::string result;
#ifdef __linux__
    FILE *file = std::fopen("/proc/cpuinfo", "r");
    if (file != nullptr)
    {
        char line[512];
        while (std::fgets(line, sizeof(line), file) != nullptr)
        {
            std::string text(line);
            const auto colon = text.find(':');
            if (colon == std::string::npos)
                continue;
            std::string key = text.substr(0, colon);
            while (!key.empty() && (key.back() == ' ' || key.back() == '\t'))
                key.pop_back();
            if (key == "model name" || key == "Model" || key == "Hardware" || key == "cpu model")
            {
                std::string value = text.substr(colon + 1);
                while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
                    value.erase(value.begin());
                while (!value.empty() && (value.back() == '\n' || value.back() == '\r' ||
                                          value.back() == ' ' || value.back() == '\t'))
                    value.pop_back();
                result = value;
                break;
            }
        }
        std::fclose(file);
    }
#endif
    if (result.empty())
        result = "unknown";
    return result;
}

inline std::string compilerString()
{
#if defined(__clang__)
    return std::string("clang ") + __clang_version__;
#elif defined(__GNUC__)
    return std::string("gcc ") + __VERSION__;
#else
    return "unknown compiler";
#endif
}

/* ------------------------------------------------------------------------- */
/* JSON                                                                      */
/* ------------------------------------------------------------------------- */

inline std::string jsonEscape(const std::string &text)
{
    std::string out;
    out.reserve(text.size() + 8);
    for (char c : text)
    {
        switch (c)
        {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            out += c;
        }
    }
    return out;
}

/** A tiny ordered JSON object writer; the reports are flat by design. */
class JsonWriter
{
    std::string m_body;
    bool m_first = true;

public:
    void value(const std::string &key, double number, int precision = 6)
    {
        char buffer[64];
        if (!std::isfinite(number))
            std::snprintf(buffer, sizeof(buffer), "null");
        else
            std::snprintf(buffer, sizeof(buffer), "%.*f", precision, number);
        raw(key, buffer);
    }

    void value(const std::string &key, long long number)
    {
        raw(key, std::to_string(number));
    }

    void value(const std::string &key, const std::string &text)
    {
        raw(key, "\"" + jsonEscape(text) + "\"");
    }

    void value(const std::string &key, bool flag)
    {
        raw(key, flag ? "true" : "false");
    }

    void distribution(const std::string &prefix, const Distribution &d, int precision = 4)
    {
        value(prefix + "_mean", d.mean, precision);
        value(prefix + "_p50", d.p50, precision);
        value(prefix + "_p90", d.p90, precision);
        value(prefix + "_p99", d.p99, precision);
        value(prefix + "_max", d.max, precision);
        value(prefix + "_min", d.min, precision);
        value(prefix + "_sd", d.sd, precision);
    }

    void raw(const std::string &key, const std::string &json)
    {
        if (!m_first)
            m_body += ",\n";
        m_first = false;
        m_body += "  \"" + jsonEscape(key) + "\": " + json;
    }

    std::string str() const { return "{\n" + m_body + "\n}\n"; }
};

inline bool writeFile(const std::string &path, const std::string &contents)
{
    FILE *file = std::fopen(path.c_str(), "w");
    if (file == nullptr)
        return false;
    const bool ok = std::fwrite(contents.data(), 1, contents.size(), file) == contents.size();
    std::fclose(file);
    return ok;
}

/* ------------------------------------------------------------------------- */
/* Signal                                                                    */
/* ------------------------------------------------------------------------- */

inline double noteFrequency(int midiNote)
{
    return 440.0 * std::pow(2.0, (midiNote - 69) / 12.0);
}

/**
 * A decaying harmonic stack with a short attack: enough for the detector to
 * see a note without depending on a sample library.
 */
inline void addPluck(std::vector<float> &buffer, int start, int midiNote, int sampleRate,
                     double amplitude)
{
    const double f0 = noteFrequency(midiNote);
    const int length = std::min<int>(static_cast<int>(sampleRate * 0.45),
                                     static_cast<int>(buffer.size()) - start);
    if (length <= 0)
        return;
    for (int i = 0; i < length; ++i)
    {
        const double t = static_cast<double>(i) / sampleRate;
        const double attack = std::min(1.0, t / 0.002);
        const double envelope = attack * std::exp(-t / 0.18);
        double sample = 0.0;
        for (int h = 1; h <= 10; ++h)
        {
            const double frequency = f0 * h;
            if (frequency > sampleRate * 0.45)
                break;
            sample += std::sin(2.0 * M_PI * frequency * t) / h;
        }
        buffer[start + i] += static_cast<float>(amplitude * envelope * sample * 0.3);
    }
}

/**
 * The filter-bank bench's repeating pluck: bursts with decaying tails, so the
 * biquads spend time at low levels, which is where denormals and the tail of
 * the per-hop cost live.
 */
inline void fillBursts(std::vector<float> &signal, double burstPeriod, int sampleRate,
                       int baseFrequency = 196)
{
    const int total = static_cast<int>(signal.size());
    for (int i = 0; i < total; ++i)
    {
        const double t = static_cast<double>(i) / sampleRate;
        const double burst = std::exp(-std::fmod(t, burstPeriod) / 0.15);
        signal[i] = static_cast<float>(0.3 * burst *
                                       (std::sin(2.0 * M_PI * baseFrequency * t) +
                                        0.5 * std::sin(2.0 * M_PI * 2 * baseFrequency * t)));
    }
}

/** Spin for `microseconds`: used to emulate a model of known cost. */
inline void spinUs(double microseconds)
{
    const auto begin = Clock::now();
    volatile double sink = 0.0;
    while (wallUs(begin, Clock::now()) < microseconds)
    {
        for (int i = 0; i < 64; ++i)
            sink = sink + static_cast<double>(i) * 1e-9;
    }
    (void)sink;
}

} // namespace perf
