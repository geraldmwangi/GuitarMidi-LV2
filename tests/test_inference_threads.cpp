/* GuitarMidi-LV2 Library
 * Copyright (C) 2022 Gerald Mwangi
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as
 * published by the Free Software Foundation; either version 3 of the
 * License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301
 * USA
 */
/*
 * Inference thread policy: NUM_INFERENCE_THREADS = 0 means automatic
 * (cores - 1, capped at 4, at least 1); an explicit value is used as given.
 *
 * Also guards the configuration plumbing: config.hpp.in used #cmakedefine
 * for NUM_INFERENCE_THREADS, which treats the 0 default as false and leaves
 * the macro undefined, so a fresh configure failed to compile
 * modelinferencer.cpp (earlier builds only worked because the CMake cache
 * still held the old default of 4). The macro must always be defined, and it
 * must be 0 (automatic) in a default configure.
 */
#include <guitarmidi/common.hpp>
#include <guitarmidi/config.hpp>

#include <cstdio>
#include <thread>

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

using GuitarMidi::effectiveInferenceThreads;

} // namespace

int main()
{
    // Automatic: one core stays free for the audio thread, capped at 4.
    CHECK(effectiveInferenceThreads(0, 0) == 1);  // hardware_concurrency unknown
    CHECK(effectiveInferenceThreads(0, 1) == 1);  // single core: no subtraction
    CHECK(effectiveInferenceThreads(0, 2) == 1);  // two cores: keep one for audio
    CHECK(effectiveInferenceThreads(0, 3) == 2);
    CHECK(effectiveInferenceThreads(0, 4) == 3);  // a four-core Pi
    CHECK(effectiveInferenceThreads(0, 5) == 4);
    CHECK(effectiveInferenceThreads(0, 8) == 4);  // big desktop: capped
    CHECK(effectiveInferenceThreads(0, 64) == 4); // very big desktop: capped

    // Explicit values are used as given, whatever the hardware reports.
    CHECK(effectiveInferenceThreads(1, 64) == 1);
    CHECK(effectiveInferenceThreads(2, 1) == 2);
    CHECK(effectiveInferenceThreads(8, 4) == 8);

    // The macro must be defined for every configuration (the #cmakedefine
    // bug left it undefined exactly when the default 0 was in effect).
#ifndef NUM_INFERENCE_THREADS
#error "config.hpp must always define NUM_INFERENCE_THREADS (0 is a real setting)"
#endif
    CHECK(NUM_INFERENCE_THREADS >= 0);

    // On this machine, the configured value must produce a sane pool.
    const unsigned int effective = effectiveInferenceThreads(
        NUM_INFERENCE_THREADS, std::thread::hardware_concurrency());
    CHECK(effective >= 1);
    if (NUM_INFERENCE_THREADS == 0)
        CHECK(effective <= 4);
    std::printf("inference threads: configured %d (%s), hardware_concurrency %u, "
                "effective %u\n",
                NUM_INFERENCE_THREADS,
                NUM_INFERENCE_THREADS == 0 ? "automatic" : "explicit",
                std::thread::hardware_concurrency(), effective);

    if (failures == 0)
        std::printf("test_inference_threads: OK\n");
    else
        std::printf("test_inference_threads: %d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
