/*
 * What the instruments beside a Raspberry Pi have in common
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_INSTRUMENTS_H
#define HW_MISC_INSTRUMENTS_H

#include <math.h>
#include "qemu/error-report.h"
#include "system/qtest.h"
#include "system/tcg.h"

/* The state of a generator of random numbers: a seed, any will do */
typedef uint64_t Noise;

/* SplitMix64, which gives the same numbers on every host */
static inline uint64_t noise_bits(Noise *noise)
{
    uint64_t z = *noise += 0x9e3779b97f4a7c15ULL;

    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

/* Over 0, up to 1 */
static inline double noise_uniform(Noise *noise)
{
    return ((noise_bits(noise) >> 11) + 1) * 0x1p-53;
}

/* Of standard deviation 1: the Box-Muller transform */
static inline double noise_normal(Noise *noise)
{
    double radius = sqrt(-2 * log(noise_uniform(noise)));

    return radius * cos(2 * M_PI * noise_uniform(noise));
}

/* Whether something of a probability of @ppm in a million happens */
static inline bool noise_happens(Noise *noise, uint32_t ppm)
{
    return noise_uniform(noise) * 1000000 <= ppm;
}

/* The guest's time is the host's then, and the instruments' is worth no more */
static inline void instrument_check_time(const char *what)
{
    if (!tcg_enabled() && !qtest_enabled()) {
        warn_report("%s: with hardware acceleration the guest runs in the "
                    "host's time: what it does and when has the host's "
                    "delays in it", what);
    }
}

#endif /* HW_MISC_INSTRUMENTS_H */
