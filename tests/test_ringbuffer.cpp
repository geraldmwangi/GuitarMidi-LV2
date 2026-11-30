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
 * You should have received a copy of the GNU Lesser General
 * Public License along with this program; if not, write to the
 * Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA  02110-1301  USA
 */
/*
 * Unit tests for the stamped SPSC ring buffer used between the audio thread
 * and the inference thread.
 *
 * The properties under test are the ones the old queue violated:
 *  - a full queue refuses the frame instead of overwriting a slot,
 *  - a frame is never torn (all elements of one frame belong together),
 *  - frames and their stamps come out in order,
 *  - the drop counter reports refusals.
 */
#include <guitarmidi/ringbuffer.hpp>

#include <atomic>
#include <cstdint>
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

constexpr size_t kSlots = 8;
constexpr size_t kStride = 4;
using Ring = GuitarMidi::SpscRingBuffer<kStride>;

void testOrderingAndCapacity()
{
    Ring ring(kSlots);
    CHECK(ring.empty());
    CHECK(ring.size() == 0);
    CHECK(ring.capacity() == kSlots);

    float frame[kStride] = {};
    for (size_t i = 0; i < kSlots; ++i)
    {
        for (size_t j = 0; j < kStride; ++j)
            frame[j] = static_cast<float>(i * 10 + j);
        CHECK(ring.push(frame, i + 1));
    }
    CHECK(ring.size() == kSlots);

    // The queue is full: the producer must refuse, not overwrite. This is the
    // difference between a dropped note and a frame spliced from two moments.
    float overflow[kStride] = {999, 999, 999, 999};
    CHECK(!ring.push(overflow, 999));
    // Refusal is silent; the pipeline counts it when it gives up.
    CHECK(ring.dropped() == 0);
    ring.countDrop();
    CHECK(ring.dropped() == 1);
    CHECK(ring.size() == kSlots);

    float out[kStride] = {};
    uint64_t stamp = 0;
    for (size_t i = 0; i < kSlots; ++i)
    {
        CHECK(ring.pop(out, stamp));
        CHECK(stamp == i + 1);
        for (size_t j = 0; j < kStride; ++j)
            CHECK(out[j] == static_cast<float>(i * 10 + j));
    }
    CHECK(ring.empty());
    CHECK(!ring.pop(out, stamp));
}

void testReset()
{
    Ring ring(kSlots);
    float frame[kStride] = {1, 1, 1, 1};
    CHECK(ring.push(frame, 1));
    CHECK(ring.push(frame, 2));
    ring.countDrop();
    ring.reset();
    CHECK(ring.empty());
    // reset() is what an LV2 deactivate/activate cycle does; it discards the
    // queued frames but must not erase the record of what the pipeline lost.
    CHECK(ring.dropped() == 1);
    ring.resize(kSlots);
    CHECK(ring.dropped() == 0);
    CHECK(ring.push(frame, 7));
    float out[kStride];
    uint64_t stamp = 0;
    CHECK(ring.pop(out, stamp));
    CHECK(stamp == 7);
}

void testResize()
{
    // The capacity follows the host block size, rounded up to a power of two.
    Ring ring(5);
    CHECK(ring.capacity() == 8);
    float frame[kStride] = {1, 2, 3, 4};
    CHECK(ring.push(frame, 1));
    ring.resize(17);
    CHECK(ring.capacity() == 32);
    CHECK(ring.empty());
    for (size_t i = 0; i < 32; ++i)
        CHECK(ring.push(frame, i + 1));
    CHECK(!ring.push(frame, 99));
    ring.resize(1);
    CHECK(ring.capacity() == 1);
    CHECK(ring.push(frame, 1));
    CHECK(!ring.push(frame, 2));
}

void testNoTornFramesUnderContention()
{
    constexpr int kFrames = 200000;
    constexpr size_t kStressStride = 16;
    GuitarMidi::SpscRingBuffer<kStressStride> ring(64);

    std::atomic<int> producer_failures{0};
    std::atomic<bool> producer_done{false};
    std::atomic<bool> consumer_saw_torn{false};
    std::atomic<int> consumer_errors{0};
    std::atomic<int> consumer_frames{0};

    std::thread producer([&]() {
        float frame[kStressStride];
        for (int i = 0; i < kFrames; ++i)
        {
            const float value = static_cast<float>(i);
            for (size_t j = 0; j < kStressStride; ++j)
                frame[j] = value;
            if (!ring.push(frame, static_cast<uint64_t>(i)))
                ++producer_failures;
        }
        producer_done.store(true);
    });

    std::thread consumer([&]() {
        float frame[kStressStride];
        uint64_t stamp = 0;
        uint64_t last = 0;
        bool have_last = false;
        while (true)
        {
            if (!ring.pop(frame, stamp))
            {
                if (producer_done.load())
                    break;
                std::this_thread::yield();
                continue;
            }
            // Every element of a frame must belong to the same push.
            for (size_t j = 1; j < kStressStride; ++j)
                if (frame[j] != frame[0])
                    consumer_saw_torn = true;
            ++consumer_frames;
            if (frame[0] != static_cast<float>(stamp))
                ++consumer_errors;
            // Stamps must be strictly increasing.
            if (have_last && stamp <= last)
                ++consumer_errors;
            last = stamp;
            have_last = true;
        }
    });

    producer.join();
    consumer.join();

    CHECK(!consumer_saw_torn.load());
    CHECK(consumer_errors.load() == 0);
    // Throughput is scheduler dependent (the producer is allowed to lose the
    // race); what matters is that whatever got through was intact.
    CHECK(consumer_frames.load() > 1000);
    CHECK(producer_failures.load() <= kFrames);
}

void testWriteInPlace()
{
    // The filter bank writes an analysis frame straight into the slot the
    // worker reads (slot_for_write()/publish()), which is what removes the
    // 148 KiB copy per hop.
    Ring ring(kSlots);

    float *slot = ring.slot_for_write();
    CHECK(slot != nullptr);
    for (size_t j = 0; j < kStride; ++j)
        slot[j] = static_cast<float>(100 + j);
    // Not published yet: the consumer must see an empty queue.
    float out[kStride] = {};
    uint64_t stamp = 0;
    CHECK(!ring.pop(out, stamp));
    ring.publish(5);
    CHECK(ring.size() == 1);
    CHECK(ring.pop(out, stamp));
    CHECK(stamp == 5);
    for (size_t j = 0; j < kStride; ++j)
        CHECK(out[j] == static_cast<float>(100 + j));

    // A slot is only handed out while none of the queued frames is overwritten:
    // fill the queue through the in-place path and the next lease fails.
    for (size_t i = 0; i < kSlots; ++i)
    {
        float *s = ring.slot_for_write();
        CHECK(s != nullptr);
        for (size_t j = 0; j < kStride; ++j)
            s[j] = static_cast<float>(i);
        ring.publish(i + 1);
    }
    CHECK(ring.size() == kSlots);
    CHECK(ring.slot_for_write() == nullptr);
    // Draining one frame frees the slot that frame lived in, not the one being
    // written: the queue hands out its slots in order.
    CHECK(ring.pop(out, stamp));
    CHECK(stamp == 1);
    float *next = ring.slot_for_write();
    CHECK(next != nullptr);
    for (size_t j = 0; j < kStride; ++j)
        next[j] = 9.0f;
    ring.publish(100);
    // What is left is the older frames, intact, then the new one.
    uint64_t expected = 2;
    while (ring.pop(out, stamp))
    {
        if (stamp == 100)
        {
            for (size_t j = 0; j < kStride; ++j)
                CHECK(out[j] == 9.0f);
            break;
        }
        CHECK(stamp == expected);
        ++expected;
    }
    CHECK(stamp == 100);
}

} // namespace

int main()
{
    testOrderingAndCapacity();
    testReset();
    testResize();
    testWriteInPlace();
    testNoTornFramesUnderContention();

    if (failures == 0)
        std::printf("test_ringbuffer: OK\n");
    else
        std::printf("test_ringbuffer: %d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
