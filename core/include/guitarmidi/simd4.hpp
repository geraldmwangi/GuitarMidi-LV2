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
#if defined(__aarch64__) || defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#elif defined(__SSE2__) || defined(_M_X64) || defined(_M_IX86_FP)
#include <emmintrin.h>
#endif

/**
 * Four-lane float arithmetic for the filter bank.
 *
 * The filter bank runs four filters per instruction: 148 = 37 x 4 filters, and
 * a group of four is exactly one note's harmonics (filter id =
 * note * NUM_HARMONICS + harmonic). One lane is one filter, so the kernel
 * keeps four filters' biquad state in registers across a whole analysis hop
 * instead of reloading it from memory for every sample.
 *
 * The operations are plain mul/add/sub (no FMA) on purpose: the scalar kernel
 * computed `b0*x + s1` and `(b1*x - a1*y) + s2`, and the vector kernel keeps
 * that exact order, so on a machine without FMA hardware (x86-64 baseline) the
 * results are bit-identical to the code this replaced. An FMA chain is
 * measurably faster on aarch64 only together with a transposed output frame,
 * which the model's tensor layout does not allow.
 *
 * The scalar fallback (no NEON, no SSE2) keeps the same four-lane shape as a
 * struct, so the kernel body, the output layout and the per-group note
 * arithmetic are shared by every target.
 */
namespace GuitarMidi
{
namespace simd4
{

#if defined(__aarch64__) || defined(__ARM_NEON) || defined(__ARM_NEON__)

    using v4 = float32x4_t;

    inline v4 load(const float *p) { return vld1q_f32(p); }
    inline void store(float *p, v4 v) { vst1q_f32(p, v); }
    inline v4 set1(float x) { return vdupq_n_f32(x); }
    inline v4 add(v4 a, v4 b) { return vaddq_f32(a, b); }
    inline v4 sub(v4 a, v4 b) { return vsubq_f32(a, b); }
    inline v4 mul(v4 a, v4 b) { return vmulq_f32(a, b); }
    inline v4 abs(v4 a) { return vabsq_f32(a); }
    inline float lane(v4 v, int k) { return vgetq_lane_f32(v, k); }

    /** The four lanes stored to four different rows, at column `n`. */
    inline void store_rows(float *const *rows, int n, v4 v)
    {
        vst1q_lane_f32(rows[0] + n, v, 0);
        vst1q_lane_f32(rows[1] + n, v, 1);
        vst1q_lane_f32(rows[2] + n, v, 2);
        vst1q_lane_f32(rows[3] + n, v, 3);
    }

#elif defined(__SSE2__) || defined(_M_X64) || defined(_M_IX86_FP)

    using v4 = __m128;

    inline v4 load(const float *p) { return _mm_loadu_ps(p); }
    inline void store(float *p, v4 v) { _mm_storeu_ps(p, v); }
    inline v4 set1(float x) { return _mm_set1_ps(x); }
    inline v4 add(v4 a, v4 b) { return _mm_add_ps(a, b); }
    inline v4 sub(v4 a, v4 b) { return _mm_sub_ps(a, b); }
    inline v4 mul(v4 a, v4 b) { return _mm_mul_ps(a, b); }
    inline v4 abs(v4 a) { return _mm_and_ps(a, _mm_castsi128_ps(_mm_set1_epi32(0x7fffffff))); }
    inline float lane(v4 v, int k)
    {
        switch (k)
        {
        case 0: return _mm_cvtss_f32(v);
        case 1: return _mm_cvtss_f32(_mm_shuffle_ps(v, v, _MM_SHUFFLE(1, 1, 1, 1)));
        case 2: return _mm_cvtss_f32(_mm_shuffle_ps(v, v, _MM_SHUFFLE(2, 2, 2, 2)));
        default: return _mm_cvtss_f32(_mm_shuffle_ps(v, v, _MM_SHUFFLE(3, 3, 3, 3)));
        }
    }

    /** The four lanes stored to four different rows, at column `n`. */
    inline void store_rows(float *const *rows, int n, v4 v)
    {
        _mm_store_ss(rows[0] + n, v);
        _mm_store_ss(rows[1] + n, _mm_shuffle_ps(v, v, _MM_SHUFFLE(1, 1, 1, 1)));
        _mm_store_ss(rows[2] + n, _mm_shuffle_ps(v, v, _MM_SHUFFLE(2, 2, 2, 2)));
        _mm_store_ss(rows[3] + n, _mm_shuffle_ps(v, v, _MM_SHUFFLE(3, 3, 3, 3)));
    }

#else

    /* Scalar fallback: same four lanes, one float each. Kept in this shape so
     * the kernel, the row stores and the audio-output path do not need a
     * second implementation. */
    struct v4
    {
        float v[4];
    };

    inline v4 load(const float *p) { return v4{{p[0], p[1], p[2], p[3]}}; }
    inline void store(float *p, v4 v)
    {
        for (int l = 0; l < 4; ++l)
            p[l] = v.v[l];
    }
    inline v4 set1(float x) { return v4{{x, x, x, x}}; }
    inline v4 add(v4 a, v4 b) { return v4{{a.v[0] + b.v[0], a.v[1] + b.v[1], a.v[2] + b.v[2], a.v[3] + b.v[3]}}; }
    inline v4 sub(v4 a, v4 b) { return v4{{a.v[0] - b.v[0], a.v[1] - b.v[1], a.v[2] - b.v[2], a.v[3] - b.v[3]}}; }
    inline v4 mul(v4 a, v4 b) { return v4{{a.v[0] * b.v[0], a.v[1] * b.v[1], a.v[2] * b.v[2], a.v[3] * b.v[3]}}; }
    inline v4 abs(v4 a)
    {
        return v4{{a.v[0] < 0.0f ? -a.v[0] : a.v[0], a.v[1] < 0.0f ? -a.v[1] : a.v[1],
                   a.v[2] < 0.0f ? -a.v[2] : a.v[2], a.v[3] < 0.0f ? -a.v[3] : a.v[3]}};
    }
    inline float lane(v4 v, int k) { return v.v[k]; }
    inline void store_rows(float *const *rows, int n, v4 v)
    {
        for (int l = 0; l < 4; ++l)
            rows[l][n] = v.v[l];
    }

#endif

    /** Lanes in one group: four filters, one note's harmonics. */
    constexpr int lanes = 4;

    /**
     * Ordered sum of the four lanes (a + b) + c) + d, the order the scalar
     * per-harmonic accumulation used, so the audio-output path stays exact.
     */
    inline float ordered_sum(v4 v)
    {
        return ((lane(v, 0) + lane(v, 1)) + lane(v, 2)) + lane(v, 3);
    }

} // namespace simd4
} // namespace GuitarMidi
