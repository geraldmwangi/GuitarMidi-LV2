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
 * Sub-hop onset placement: the smoothed confidence crosses the threshold
 * somewhere inside the hop, and the event is placed there instead of always
 * at the hop end. Events used to be stamped at the hop end, which quantised
 * every note-on to a 256-sample grid (up to 5.3 ms) that nothing accounted
 * for.
 */
#include <guitarmidi/onset.hpp>

#include <cstdio>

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

constexpr int kHop = 256;

} // namespace

int main()
{
    using GuitarMidi::onsetBasePosition;
    using GuitarMidi::onsetFramePosition;

    // Crossing halfway through the ramp: the onset is half a hop before the end.
    CHECK(onsetFramePosition(kHop, 0.0f, 1.6f, 0.8f, kHop, 512) == kHop - kHop / 2);

    // Crossed almost at the end: a few samples of shift.
    CHECK(onsetFramePosition(kHop, 0.0f, 0.81f, 0.8f, kHop, 512) == 253);

    // Crossed early in the ramp: most of the hop is subtracted.
    CHECK(onsetFramePosition(kHop, 0.0f, 8.0f, 0.8f, kHop, 512) == 26);

    // No rise (already above threshold): place at the hop end.
    CHECK(onsetFramePosition(kHop, 0.9f, 0.9f, 0.8f, kHop, 512) == kHop);

    // Small block: clamped into the block instead of going negative.
    CHECK(onsetFramePosition(64, 0.0f, 1.6f, 0.8f, kHop, 64) == 0);

    // Block end position is clamped to the last frame.
    CHECK(onsetFramePosition(512, 0.0f, 1.6f, 0.8f, kHop, 512) == 512 - 128);

    // Degenerate inputs do not crash.
    CHECK(onsetFramePosition(0, 0.0f, 1.0f, 0.8f, 0, 0) == 0);
    CHECK(onsetFramePosition(10, 0.0f, 1.0f, 0.8f, kHop, 0) == 0);

    /* The base is the end of the hop the result was computed from, so it must
     * not move when the same result is applied one or more hops later: a
     * result for hop N is applied during the processing of hop N+age, and the
     * interpolation must stay anchored to hop N. Taking the offset from the
     * hop being processed instead made every note-on one hop late — the
     * pipeline test cannot see that bias, because at hop-sized blocks the
     * clamp below hides all placement. */
    for (uint64_t age = 1; age <= 3; ++age)
    {
        // Same result, applied 1..3 hops later: same base every time.
        for (int64_t k = 1; k <= 3; ++k)
            CHECK(onsetBasePosition(kHop * (1 + age) + k * kHop, age + k, kHop) ==
                  onsetBasePosition(kHop * (1 + age), age, kHop));
        // ... which is the end of hop N, in the current block's frames.
        CHECK(onsetBasePosition(kHop * (1 + age), age, kHop) == kHop);
    }

    // A hop that ended in an earlier block than the one being processed (the
    // common case: the host calls process() once per block) is at its
    // earliest legal position, the block start.
    CHECK(onsetBasePosition(kHop - 1, 1, kHop) == 0);
    CHECK(onsetBasePosition(kHop, 1, kHop) == 0);
    CHECK(onsetBasePosition(kHop - 1, 4, kHop) == 0);

    // The analysis hop is scaled on the resampled path (235 frames at 44.1
    // kHz), so the base follows the host frame count, not the native one.
    CHECK(onsetBasePosition(4 * 235, 2, 235) == 2 * 235);
    CHECK(onsetBasePosition(4 * kHop, 2, kHop) == 2 * kHop);

    // Degenerate inputs: no hop length, and an age far past the block.
    CHECK(onsetBasePosition(kHop, 1, 0) == kHop);
    CHECK(onsetBasePosition(0, 1, kHop) == 0);
    CHECK(onsetBasePosition(kHop, 1ull << 40, kHop) == 0);

    // Composed with the interpolation: the crossing lands in the hop the
    // result describes, one hop earlier than the hop being processed.
    CHECK(onsetFramePosition(onsetBasePosition(2 * kHop, 1, kHop), 0.0f, 1.6f, 0.8f, kHop, 4 * kHop) ==
          kHop - kHop / 2);

    if (failures == 0)
        std::printf("test_onset: OK\n");
    else
        std::printf("test_onset: %d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
