#pragma once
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
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 */
#include <cstdint>

namespace GuitarMidi
{

/**
 * MPE-style channel pool: every sounding note gets its own member channel
 * (2..16) so an MPE instrument can apply per-note bend and aftertouch.
 * Channel 1 is the MPE master channel and is never allocated.
 *
 * When all fifteen member channels are busy, the least recently allocated one
 * is reused: a sixteenth simultaneous note steals the oldest voice, which is
 * what an MPE source is expected to do. Releasing a channel that is not a
 * member channel (the base channel 1, or an out-of-range value) is a no-op,
 * so a caller can release whatever channel it emitted on.
 *
 * All state is plain integers touched from the audio thread only; allocate(),
 * release() and reset() never allocate.
 */
class MpeChannelPool
{
public:
    static constexpr int kFirstMember = 2;
    static constexpr int kLastMember = 16;

    /** Returns a free member channel, or steals the oldest when all are busy. */
    int allocate()
    {
        for (int channel = kFirstMember; channel <= kLastMember; ++channel)
            if (!m_used[channel])
                return take(channel);
        // All busy: steal the oldest allocation.
        int oldest = kFirstMember;
        for (int channel = kFirstMember; channel <= kLastMember; ++channel)
            if (m_age[channel] < m_age[oldest])
                oldest = channel;
        return take(oldest);
    }

    /** Frees a member channel; anything outside 2..16 is ignored. */
    void release(int channel)
    {
        if (channel >= kFirstMember && channel <= kLastMember)
            m_used[channel] = false;
    }

    /** Forgets every allocation, e.g. when all held notes are cleared. */
    void reset()
    {
        for (bool &used : m_used)
            used = false;
        for (uint32_t &age : m_age)
            age = 0;
        m_counter = 0;
    }

private:
    int take(int channel)
    {
        m_used[channel] = true;
        m_age[channel] = ++m_counter;
        return channel;
    }

    bool m_used[kLastMember + 1] = {};
    uint32_t m_age[kLastMember + 1] = {};
    uint32_t m_counter = 0;
};

} // namespace GuitarMidi
