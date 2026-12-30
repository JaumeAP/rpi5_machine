/*
 * Best rate of libc memcpy between two 32 MiB buffers, in MB/s.
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SIZE (32u << 20)

int main(void)
{
    char *from = malloc(SIZE), *to = malloc(SIZE);
    double best = 0;

    if (!from || !to)
        return 1;
    memset(from, 1, SIZE);
    memset(to, 2, SIZE);
    for (int i = 0; i < 100; i++) {
        struct timespec a, b;
        double seconds;

        from[i] = (char)i;
        clock_gettime(CLOCK_MONOTONIC, &a);
        memcpy(to, from, SIZE);
        clock_gettime(CLOCK_MONOTONIC, &b);
        seconds = (b.tv_sec - a.tv_sec) + (b.tv_nsec - a.tv_nsec) / 1e9;
        if (to[i] != (char)i)
            return 1;
        if (SIZE / seconds / 1e6 > best)
            best = SIZE / seconds / 1e6;
    }
    printf("%.0f\n", best);
    return 0;
}
