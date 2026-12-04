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
/*
 * MPE channel allocation: every sounding note gets a member channel, freed on
 * release, and the oldest is stolen when all fifteen are busy.
 */
#include <guitarmidi/mpechannelpool.hpp>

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

} // namespace

int main()
{
    using GuitarMidi::MpeChannelPool;

    MpeChannelPool pool;
    std::vector<int> channels;
    constexpr int kMembers = MpeChannelPool::kLastMember - MpeChannelPool::kFirstMember + 1;
    for (int i = 0; i < kMembers; ++i)
    {
        const int channel = pool.allocate();
        CHECK(channel >= MpeChannelPool::kFirstMember);
        CHECK(channel <= MpeChannelPool::kLastMember);
        for (int other : channels)
            CHECK(other != channel);
        channels.push_back(channel);
    }
    CHECK(static_cast<int>(channels.size()) == kMembers);

    // All busy: the next allocation steals the oldest, which was channels[0].
    const int stolen = pool.allocate();
    CHECK(stolen == channels[0]);

    // A released channel is reused before anything is stolen.
    const int freed = channels[1];
    pool.release(freed);
    CHECK(pool.allocate() == freed);

    // Out-of-range releases are ignored, including the MPE master channel.
    pool.release(0);
    pool.release(1);
    pool.release(17);

    pool.reset();
    const int afterReset = pool.allocate();
    CHECK(afterReset == MpeChannelPool::kFirstMember);

    if (failures == 0)
        std::printf("test_mpe: OK\n");
    else
        std::printf("test_mpe: %d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
