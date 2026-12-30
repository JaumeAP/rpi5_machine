/*
 * Linked into Linpack in place of clock(), which counts processor time only and
 * so would not see the time that the speed limit takes away.
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <time.h>

clock_t clock(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * CLOCKS_PER_SEC + t.tv_nsec / (1000000000L / CLOCKS_PER_SEC);
}
