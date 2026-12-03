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
#include <complex>
#include <cmath>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace GuitarMidi
{
    /**
     * Designs a 4th-order Butterworth bandpass filter (two Transposed Direct
     * Form II sections) with the bilinear transform, normalised to unity gain
     * at the centre frequency.
     *
     * It lives in a header so the tests can design the same coefficients and
     * run an independent scalar reference against the vectorised kernel.
     */
    inline void design_butterworth_bandpass_N2(
        double fc, double bw, double fs,
        float b0[2], float b1[2], float b2[2],
        float a1[2], float a2[2])
    {
        using cd = std::complex<double>;

        const double f_lo = fc - bw * 0.5;
        const double f_hi = fc + bw * 0.5;

        const double w_lo = 2.0 * fs * std::tan(M_PI * f_lo / fs);
        const double w_hi = 2.0 * fs * std::tan(M_PI * f_hi / fs);
        const double w0 = std::sqrt(w_lo * w_hi); // analog center (rad/s)
        const double BW = w_hi - w_lo;            // analog bandwidth (rad/s)

        cd lp_poles[2];
        lp_poles[0] = cd(-std::sin(M_PI / 4.0), std::cos(M_PI / 4.0));
        lp_poles[1] = std::conj(lp_poles[0]);

        cd bp_poles[4];
        for (int k = 0; k < 2; ++k)
        {
            const cd hp = 0.5 * BW * lp_poles[k];
            const cd disc = std::sqrt(hp * hp - cd(w0 * w0, 0.0));
            bp_poles[2 * k] = hp + disc;
            bp_poles[2 * k + 1] = hp - disc;
        }

        const double K = 2.0 * fs;
        cd z_poles[4];
        for (int i = 0; i < 4; ++i)
            z_poles[i] = (K + bp_poles[i]) / (K - bp_poles[i]);

        cd z_zeros[4];
        z_zeros[0] = cd(1.0, 0.0);
        z_zeros[1] = cd(1.0, 0.0);
        z_zeros[2] = cd(-1.0, 0.0);
        z_zeros[3] = cd(-1.0, 0.0);

        const cd p_sec[2][2] = {
            {z_poles[0], z_poles[2]}, // section 0 (conjugate pair)
            {z_poles[1], z_poles[3]}  // section 1 (conjugate pair)
        };
        const cd z_sec[2][2] = {
            {cd(1.0, 0.0), cd(-1.0, 0.0)}, // one +1, one -1
            {cd(1.0, 0.0), cd(-1.0, 0.0)}};

        double sec_b0[2], sec_b1[2], sec_b2[2];
        double sec_a1[2], sec_a2[2];

        for (int s = 0; s < 2; ++s)
        {
            // Numerator from zeros z1, z2:
            //   (1 - z1 z^-1)(1 - z2 z^-1) = 1 - (z1+z2) z^-1 + z1 z2 z^-2
            const cd zsum = z_sec[s][0] + z_sec[s][1];
            const cd zprd = z_sec[s][0] * z_sec[s][1];
            sec_b0[s] = 1.0;
            sec_b1[s] = -zsum.real();
            sec_b2[s] = zprd.real();

            // Denominator from poles:
            const cd psum = p_sec[s][0] + p_sec[s][1]; // real (conjugate pair)
            const cd pprd = p_sec[s][0] * p_sec[s][1]; // real
            sec_a1[s] = -psum.real();
            sec_a2[s] = pprd.real();
        }

        const double wc = 2.0 * M_PI * fc / fs;
        const cd ejw = std::exp(cd(0.0, -wc)); // z^-1 at center
        const cd ejw2 = ejw * ejw;             // z^-2

        cd H = cd(1.0, 0.0);
        for (int s = 0; s < 2; ++s)
        {
            const cd num = sec_b0[s] + sec_b1[s] * ejw + sec_b2[s] * ejw2;
            const cd den = 1.0 + sec_a1[s] * ejw + sec_a2[s] * ejw2;
            H *= num / den;
        }
        const double scale = 1.0 / std::abs(H);

        sec_b0[0] *= scale;
        sec_b1[0] *= scale;
        sec_b2[0] *= scale;

        for (int s = 0; s < 2; ++s)
        {
            b0[s] = (float)sec_b0[s];
            b1[s] = (float)sec_b1[s];
            b2[s] = (float)sec_b2[s];
            a1[s] = (float)sec_a1[s];
            a2[s] = (float)sec_a2[s];
        }
    }
    /**
     * Group delay of one biquad section at `w` rad/sample, in samples.
     *
     * From the phase derivative of H(z) = (b0 + b1 z^-1 + b2 z^-2) /
     * (1 + a1 z^-1 + a2 z^-2), by numeric differentiation: this is setup-time
     * code, not audio-path code.
     */
    inline double biquadGroupDelaySamples(double w, double b0, double b1, double b2,
                                          double a1, double a2)
    {
        const auto phase = [&](double w_rad)
        {
            const std::complex<double> z = std::polar(1.0, -w_rad);
            return std::arg((b0 + b1 * z + b2 * z * z) / (1.0 + a1 * z + a2 * z * z));
        };
        constexpr double h = 1e-6;
        return -(phase(w + h) - phase(w - h)) / (2.0 * h);
    }

    /**
     * The bandpass's own delay at its centre frequency, in milliseconds, in the
     * two forms worth quoting next to a measured detection latency.
     *
     * `rule_ms` is the textbook figure for a resonant second-order bandpass,
     * 2Q/w_c = Q/(pi*fc) seconds, i.e. independent of the sample rate.
     * `exact_ms` is the group delay of the two sections this design actually
     * produces, summed at fc: a 4th-order Butterworth bandpass with an overall
     * Q splits its poles into two sections of higher individual Q, so it comes
     * out about 1.4x the rule of thumb. The overall delay for butterworth is computed as 2*Q/w_c 
     *
     * Neither is a delay a host can compensate, and neither is the detection
     * latency: a detector does not wait for the filter to settle, it reacts to
     * its envelope crossing a threshold on the way. They are the floor the
     * detector's decision time stands on.
     */
    struct BandpassLatency
    {
        double rule_ms = 0.0;
        double exact_ms = 0.0;
    };

    inline BandpassLatency bandpassLatency(double centre_hz, double q, double samplerate)
    {
        BandpassLatency latency;
        if (centre_hz <= 0.0 || q <= 0.0 || samplerate <= 0.0)
            return latency;
        latency.rule_ms = 1000.0 * q / (M_PI * centre_hz);
        float b0[2], b1[2], b2[2], a1[2], a2[2];
        design_butterworth_bandpass_N2(centre_hz, centre_hz / q, samplerate, b0, b1, b2, a1, a2);
        const double w = 2.0 * M_PI * centre_hz / samplerate;
        double samples = 0.0;
        for (int section = 0; section < 2; ++section)
            samples += biquadGroupDelaySamples(w, b0[section], b1[section], b2[section],
                                              a1[section], a2[section]);
        latency.exact_ms = 1000.0 * samples / samplerate;
        return latency;
    }

} // namespace GuitarMidi
