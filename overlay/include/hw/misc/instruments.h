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
#include "qemu/notify.h"
#include "qemu/timer.h"

/* The state of a generator of random numbers: a seed, any will do */
typedef uint64_t Noise;

/* Of standard deviation 1 */
double noise_normal(Noise *noise);
/* Whether something of a probability of @ppm in a million happens */
bool noise_happens(Noise *noise, uint32_t ppm);

/*
 * Warn, for an instrument that tells the time, that with an accelerator the
 * guest's time is the host's, and the instrument's is worth no more
 */
void instrument_check_time(const char *what);

/* The file of a recorder. "failed" is that it could not be written: it ends */
typedef struct InstrumentLog {
    const char *what;
    char *name;
    FILE *file;
    QEMUTimer *flush;
    Notifier exit;
    bool failed;
} InstrumentLog;

bool instrument_log_open(InstrumentLog *log, const char *what,
                         const char *name, Error **errp);
void instrument_log_printf(InstrumentLog *log, const char *fmt, ...)
    G_GNUC_PRINTF(2, 3);
void instrument_log_close(InstrumentLog *log);

#endif /* HW_MISC_INSTRUMENTS_H */
