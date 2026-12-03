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
#include <cstdint>

#if defined(__SSE2__) || defined(_M_X64) || defined(_M_IX86_FP)
#include <xmmintrin.h>
#endif

namespace GuitarMidi
{
    /**
     * Enables flush-to-zero for the calling thread.
     *
     * The filter bank is a chain of 148 resonant biquads. When a note decays,
     * their states cross into the subnormal range, where every multiply and
     * add can cost tens to hundreds of cycles - the penalty is worst on
     * aarch64, where the FPCR flush-to-zero bit is off by default, and it
     * shows up as a jittery tail on the audio thread rather than as a higher
     * mean. Nothing in the DSP depends on subnormals: their contribution is
     * below the resolution of the analysis, so flushing them to zero is both
     * inaudible and what every audio application does (Ardour sets MXCSR this
     * way for its process threads).
     *
     * Set it once, from the first process() call - that is the thread that runs
     * the DSP. LV2 does not promise that activate() runs on the audio thread,
     * and the setting is per thread.
     *
     * The flag also applies to whatever else the host runs on that thread; the
     * only effect is that values of order 1e-38 and below become zero, which is
     * far below anything audible or measurable in a 32-bit float signal.
     */
    inline void enableFlushToZero()
    {
#if defined(__aarch64__)
        uint64_t fpcr = 0;
        __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
        fpcr |= (uint64_t{1} << 24); // FZ: flush-to-zero
        __asm__ volatile("msr fpcr, %0" : : "r"(fpcr));
#elif defined(__SSE2__) || defined(_M_X64) || defined(_M_IX86_FP)
        const unsigned int csr = _mm_getcsr();
        // bit 15 FTZ (flush to zero), bit 6 DAZ (denormals are zero): DAZ also
        // stops subnormal *inputs* (the state vectors) from taking the slow
        // path on the first multiply.
        _mm_setcsr(csr | 0x8000u | 0x0040u);
#else
        // No flush-to-zero control on this target; nothing to do.
#endif
    }
} // namespace GuitarMidi
