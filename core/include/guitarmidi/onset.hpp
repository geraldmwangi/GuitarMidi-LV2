#pragma once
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
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace GuitarMidi
{

/**
 * Where inside an analysis hop did the onset happen?
 *
 * The onset confidence is smoothed with a one-pole filter and compared against
 * a threshold, so the crossing happened somewhere between the previous and the
 * current hop. Treating the ramp as linear between the two gives the fraction
 * `t` of the hop at which the threshold was crossed, and therefore how far
 * before the hop end the note started.
 *
 * `hopEndPos` is the frame position of the end of the hop the crossing was
 * interpolated in (see onsetBasePosition()), in the block that emits the
 * event. Returns a frame position clamped into the block.
 */
inline int64_t onsetFramePosition(int64_t hopEndPos, float previous, float current,
                                  float threshold, int hopLength, int64_t blockSize)
{
    if (hopLength <= 0)
        return std::max<int64_t>(0, hopEndPos);
    if (blockSize <= 0)
        blockSize = 1;

    float t = 1.0f;
    const float rise = current - previous;
    if (rise > 1e-6f)
        t = (threshold - previous) / rise;
    t = std::max(0.0f, std::min(1.0f, t));

    // t = 1 means the threshold was crossed at the hop end, t = 0 at its start.
    const int64_t offset = static_cast<int64_t>(std::lround((1.0f - t) * hopLength));
    int64_t position = hopEndPos - offset;
    if (position < 0)
        position = 0;
    if (position >= blockSize)
        position = blockSize - 1;
    return position;
}

/**
 * Base position for onsetFramePosition(): the end of the hop the result was
 * computed from, in the coordinates of the block that emits the event.
 *
 * A result for hop N is applied during the processing of a later hop, so
 * `hopEndPos` (the end of the hop being processed now) is `age` hops after the
 * end of hop N. `age` is at least 1 (a result is never emitted before the hop
 * it describes has completed) and grows when a result arrives after its
 * scheduled hop instead of being dropped. The smoothed
 * confidence pair the crossing is interpolated from belongs to hop N, so the
 * offset has to be subtracted from *that* hop's end, not from the current
 * one: using the current hop end stamps every note-on one hop late.
 *
 * `hopFrames` is one hop in the frames of this block: BUFFER_SIZE at the
 * native rate, scaled on the resampled path (235 at 44.1 kHz).
 *
 * When hop N ended in an earlier block than the one being processed, the
 * position is negative and the block boundary forces the result to the start
 * of the current block: an event can only be stamped inside the block that
 * emits it, and its start is the earliest legal time. (With hop-sized blocks
 * this is the fast path every hop.)
 */
inline int64_t onsetBasePosition(int64_t hopEndPos, uint64_t age, int64_t hopFrames)
{
    if (hopFrames <= 0)
        return std::max<int64_t>(0, hopEndPos);
    if (hopEndPos <= 0 || age > static_cast<uint64_t>(hopEndPos / hopFrames))
        return 0;
    return hopEndPos - static_cast<int64_t>(age) * hopFrames;
}

} // namespace GuitarMidi
