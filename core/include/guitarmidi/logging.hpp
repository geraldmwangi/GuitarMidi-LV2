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
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301
 * USA
 */

#include <time.h>
#include <guitarmidi/config.hpp>
#include <stdarg.h>

/**
 * A logging sink. The core never formats anything itself: it hands the format
 * string and the va_list to the sink the instance was given, and the sink
 * (the LV2 wrapper's LV2Logger, or a console logger in the test harness)
 * decides what to do with them.
 */
class LoggingAPI
{
public:
    virtual void info(const char *info_message, va_list args) = 0;
    virtual void error(const char *error_message, va_list args) = 0;
    virtual void warn(const char *warn_message, va_list args) = 0;
    virtual ~LoggingAPI() = default;
};

/**
 * One plugin instance's logging front end.
 *
 * The sink belongs to the instance — the LV2 wrapper owns an LV2Logger per
 * plugin instance — and outlives everything that logs through it, so there is
 * no ownership to arbitrate and nothing to synchronise: a log call is a
 * pointer read and a call. That is what makes the few calls the audio thread
 * makes (freewheel and offline mode changes, the one-time schedule-clamp
 * warning) safe: they cannot block, and they cannot touch a sink another
 * instance has replaced. The previous design kept one process-wide logger that
 * `setLogger()` deleted out from under whoever was using it.
 *
 * A default-constructed Logger has no sink and discards everything, which is
 * what the tools and most of the unit tests use.
 *
 * The sink takes `const char *` rather than `std::string`: taking a string by
 * value allocated on every call, including the ones run() makes.
 */
class Logger
{
    LoggingAPI *m_api = nullptr;

public:
    Logger() = default;
    explicit Logger(LoggingAPI *api) : m_api(api) {}

    /**
     * Attaches the sink. Setup only: call it before the instance logs from
     * more than one thread.
     */
    void setAPI(LoggingAPI *api) { m_api = api; }
    LoggingAPI *api() const { return m_api; }

    void info(const char *info_message, ...) const
    {
        if (m_api == nullptr)
            return;
        va_list args;
        va_start(args, info_message);
        m_api->info(info_message, args);
        va_end(args);
    }

    void error(const char *error_message, ...) const
    {
        if (m_api == nullptr)
            return;
        va_list args;
        va_start(args, error_message);
        m_api->error(error_message, args);
        va_end(args);
    }

    void warn(const char *warn_message, ...) const
    {
        if (m_api == nullptr)
            return;
        va_list args;
        va_start(args, warn_message);
        m_api->warn(warn_message, args);
        va_end(args);
    }
};
