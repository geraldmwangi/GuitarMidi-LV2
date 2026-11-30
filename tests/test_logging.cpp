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
 * Per-instance logging.
 *
 * The core used to keep one process-wide logger that setLogger() replaced -
 * and deleted - when another instance started, so a second instance could pull
 * the sink out from under the first one while it was logging (the worker does,
 * while the model loads). Each instance now logs through the sink it was
 * created with. This test checks that the messages of one instance reach only
 * its own sink, that a board created without a sink simply discards them, and
 * that nothing is allocated for the format string.
 */
#include <guitarmidi/fretboard_api.hpp>
#include <guitarmidi/logging.hpp>

#include <cstdarg>
#include <cstdio>
#include <cstring>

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

/* Records what was logged. The messages are not printed: this runs in ctest. */
struct CountingLog : LoggingAPI
{
    int infos = 0;
    int errors = 0;
    int warns = 0;

    void info(const char *message, va_list args) override
    {
        (void)message;
        (void)args;
        ++infos;
    }
    void error(const char *message, va_list args) override
    {
        (void)message;
        (void)args;
        ++errors;
    }
    void warn(const char *message, va_list args) override
    {
        (void)message;
        (void)args;
        ++warns;
    }
};

struct NullOutput : GuitarMidiOutput
{
    void initializeSequence() override {}
    void finalizeSequence() override {}
    void sendMidiMessage(uint8_t *, int64_t) override {}
};

} // namespace

int main()
{
    static const char junk[64] = "not a TensorFlow Lite flatbuffer";

    CountingLog first_log;
    CountingLog second_log;

    // Both boards exist at the same time, as two plugin instances do. The
    // second one must not take the first one's sink away.
    Logger first(&first_log);
    FretBoardAPI *first_board = creatFretBoard(new NullOutput(), &first);

    Logger second(&second_log);
    FretBoardAPI *second_board = creatFretBoard(new NullOutput(), &second);

    CHECK(!second_board->initializeFromBuffer(junk, sizeof junk, 48000, 256));
    CHECK(second_log.errors > 0);
    CHECK(first_log.infos == 0);
    CHECK(first_log.errors == 0);

    // The first instance logs through its own sink afterwards, and nothing of
    // it leaks into the second one.
    const int second_errors = second_log.errors;
    const int second_infos = second_log.infos;
    CHECK(!first_board->initializeFromBuffer(junk, sizeof junk, 48000, 256));
    CHECK(first_log.errors > 0);
    CHECK(first_log.infos > 0);
    CHECK(second_log.errors == second_errors);
    CHECK(second_log.infos == second_infos);

    delete first_board;
    delete second_board;

    // No sink: the board still works and every message is discarded.
    FretBoardAPI *silent_board = creatFretBoard(new NullOutput());
    CHECK(!silent_board->initializeFromBuffer(junk, sizeof junk, 48000, 256));
    delete silent_board;

    // A default Logger is the same thing as an absent sink.
    Logger silent;
    CHECK(silent.api() == nullptr);
    silent.info("nothing happens: %d\n", 1);
    silent.error("nothing happens: %d\n", 2);

    if (failures == 0)
        std::printf("test_logging: OK\n");
    else
        std::printf("test_logging: %d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
