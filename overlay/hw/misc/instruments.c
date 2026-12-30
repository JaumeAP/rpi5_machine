/*
 * What the instruments beside a Raspberry Pi have in common
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/misc/instruments.h"
#include "system/qtest.h"
#include "system/system.h"
#include "system/tcg.h"

/* What a killed QEMU leaves lacks at most this */
#define FLUSH_MS                100

/* SplitMix64, which gives the same numbers on every host */
static uint64_t noise_bits(Noise *noise)
{
    uint64_t z = *noise += 0x9e3779b97f4a7c15ULL;

    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

/* Over 0, up to 1 */
static double noise_uniform(Noise *noise)
{
    return ((noise_bits(noise) >> 11) + 1) * 0x1p-53;
}

double noise_normal(Noise *noise)
{
    /* The Box-Muller transform */
    double radius = sqrt(-2 * log(noise_uniform(noise)));

    return radius * cos(2 * M_PI * noise_uniform(noise));
}

bool noise_happens(Noise *noise, uint32_t ppm)
{
    return noise_uniform(noise) * 1000000 <= ppm;
}

void instrument_check_time(const char *what)
{
    if (!tcg_enabled() && !qtest_enabled()) {
        warn_report("%s: with hardware acceleration the guest runs in the "
                    "host's time: what it does and when has the host's "
                    "delays in it", what);
    }
}

/* Better a recording that ends than one with a hole that nothing tells of */
static void instrument_log_fail(InstrumentLog *log)
{
    log->failed = true;
    error_report("%s: cannot write to %s: %s: the recording ends there",
                 log->what, log->name, strerror(errno));
    /* Now, as what is in its buffer would be written at the exit */
    fclose(log->file);
    log->file = NULL;
}

static void instrument_log_flush(void *opaque)
{
    InstrumentLog *log = opaque;

    if (!log->failed && fflush(log->file)) {
        instrument_log_fail(log);
    }
}

static void instrument_log_exit(Notifier *notifier, void *data)
{
    instrument_log_flush(container_of(notifier, InstrumentLog, exit));
}

bool instrument_log_open(InstrumentLog *log, const char *what,
                         const char *name, Error **errp)
{
    if (!name) {
        error_setg(errp, "a %s needs a file", what);
        return false;
    }
    log->file = fopen(name, "w");
    if (!log->file) {
        error_setg_file_open(errp, errno, name);
        return false;
    }
    log->what = what;
    log->name = g_strdup(name);
    log->flush = timer_new_ms(QEMU_CLOCK_REALTIME, instrument_log_flush, log);
    log->exit.notify = instrument_log_exit;
    qemu_add_exit_notifier(&log->exit);
    return true;
}

void instrument_log_printf(InstrumentLog *log, const char *fmt, ...)
{
    va_list ap;
    int rc;

    if (log->failed) {
        return;
    }
    va_start(ap, fmt);
    rc = vfprintf(log->file, fmt, ap);
    va_end(ap);
    if (rc < 0) {
        instrument_log_fail(log);
    } else if (!timer_pending(log->flush)) {
        timer_mod(log->flush,
                  qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + FLUSH_MS);
    }
}

void instrument_log_close(InstrumentLog *log)
{
    instrument_log_flush(log);
    qemu_remove_exit_notifier(&log->exit);
    timer_free(log->flush);
    if (log->file) {
        fclose(log->file);
    }
    g_free(log->name);
}
