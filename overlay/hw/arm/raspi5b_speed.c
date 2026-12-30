/*
 * Raspberry Pi 5 Model B: hold a faster host's cores to a Pi 5's speed
 *
 * With hvf the guest's code runs on the host's cores, at their speed. At
 * start-up a fixed load is timed on this host, and its speed over the one it
 * has on a Pi 5 says how many times too fast the guest would run. A thread
 * then compares, every millisecond, the CPU time each vCPU has used with the
 * time that has passed, and has a vCPU that is ahead of a Pi 5 wait until it
 * no longer is. One that waits for an interrupt uses no CPU time and is left
 * alone, and the guest's clock keeps real time.
 *
 * The wait is a busy one: macOS slows a core down, or moves the thread to a
 * slower one, when the thread sleeps often. What it computes meanwhile has a
 * known speed on the core the load was timed on, so each wait also tells how
 * fast the vCPU's core is now, and the vCPU's CPU time is worth that much.
 *
 * This is one factor for all code: a mix unlike the load's, floating point or
 * memory copies above all, still runs at another speed than on a Pi 5. Nor
 * is it exact within a few milliseconds, the length of the waits.
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/arm/raspi5b_speed.h"

#ifdef CONFIG_DARWIN

#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "hw/core/cpu.h"
#include <mach/mach.h>
#include <pthread/qos.h>

/*
 * The load's speed on a Pi 5 core at 2.4 GHz, in MB/s. Not measured on one:
 * derived on an Apple M5 Max from the published 7-Zip 16.02 result of a Pi 5
 * (3305 MIPS with one thread), the guest's own there without a limit (8914,
 * the median of three) and the load's speed there (30.1 MB/s).
 */
#define SPEED_PI5           (30.1 * 3305 / 8914)

#define SPEED_LOAD_SIZE     (2 * MiB)
#define SPEED_LOAD_RUNS     5
#define SPEED_HASH_BITS     16

#define SPEED_TICK_NS       SCALE_MS
/* What a vCPU that waited too long, or did nothing, may catch up */
#define SPEED_CREDIT_NS     (2 * SCALE_MS)
/* The longest wait, so that a vCPU always answers QEMU soon */
#define SPEED_WAIT_MAX_NS   (5 * SCALE_MS)

typedef struct SpeedCPU {
    CPUState *cpu;
    int64_t last_ns;    /* when the vCPU was last looked at */
    int64_t cpu_ns;     /* the CPU time it had used then */
    int64_t ahead_ns;   /* how far ahead of a Pi 5 it was then */
    /* Written by the vCPU's thread, before it clears waiting */
    int64_t waited_ns;  /* the CPU time that the last wait used */
    double core;        /* its core's speed over the one the load ran on, mean */
    bool waiting;       /* a wait is queued or under way */
} SpeedCPU;

/* How many times as fast as a Pi 5's core the core the load ran on is */
static double speed_ratio;
/* What speed_wait() returns on that core */
static double speed_wait_reference;

/* Text-like data: words of a small vocabulary, in no order */
static void speed_fill(uint8_t *data, size_t size)
{
    uint32_t x = 2712;

    for (size_t i = 0; i < size;) {
        x = x * 1664525 + 1013904223;
        uint32_t word = (x >> 16) % 4096;
        unsigned length = 2 + word % 9;

        for (unsigned j = 0; j < length && i < size; j++) {
            data[i++] = 'a' + (word * (j + 7) >> 3) % 26;
        }
        if (i < size) {
            data[i++] = ' ';
        }
    }
}

/*
 * An LZ77 match finder with hash chains, as compressors run: loads that
 * depend on loads, compares and branches that are hard to predict. Returns
 * what it found, for the compiler to keep it all.
 */
static uint32_t speed_load(const uint8_t *data, size_t size, uint32_t *head,
                           uint32_t *prev)
{
    uint32_t sum = 0;

    memset(head, 0, sizeof(*head) << SPEED_HASH_BITS);
    for (size_t i = 1; i + 64 < size;) {
        uint32_t hash = (data[i] | data[i + 1] << 8 | data[i + 2] << 16) *
                        2654435761u >> (32 - SPEED_HASH_BITS);
        uint32_t at = head[hash];
        unsigned best = 0;

        prev[i] = at;
        head[hash] = i;
        for (unsigned tries = 0; at && tries < 16; tries++, at = prev[at]) {
            unsigned length = 0;

            while (length < 64 && data[at + length] == data[i + length]) {
                length++;
            }
            if (length > best) {
                best = length;
                sum += i - at;
            }
        }
        sum = rol32(sum, 5) ^ best;
        i += best > 3 ? best / 2 : 1;
    }
    return sum;
}

/*
 * Compute for @ns, multiplications that each need the one before, and return
 * how many were done per nanosecond: the core's clock, in effect
 */
static double speed_wait(int64_t ns)
{
    int64_t start = get_clock(), now;
    uint64_t value = start, steps = 0;

    do {
        for (int i = 0; i < 256; i++) {
            value = value * 6364136223846793005ull + 1442695040888963407ull;
            /* Keeps the compiler from working the loop out */
            asm volatile("" : "+r"(value));
        }
        steps += 256;
        now = get_clock();
    } while (now - start < ns);
    return (double)steps / (now - start);
}

/* The load's speed on this host, in MB/s: the best run, on a fast core */
static double speed_measure(void)
{
    g_autofree uint8_t *data = g_malloc(SPEED_LOAD_SIZE);
    g_autofree uint32_t *prev = g_new0(uint32_t, SPEED_LOAD_SIZE);
    g_autofree uint32_t *head = g_new(uint32_t, 1 << SPEED_HASH_BITS);
    int64_t best = INT64_MAX;

    speed_fill(data, SPEED_LOAD_SIZE);
    for (int i = 0; i < SPEED_LOAD_RUNS; i++) {
        int64_t start = get_clock();
        uint32_t result = speed_load(data, SPEED_LOAD_SIZE, head, prev);

        /* The result is used, as far as the compiler knows */
        asm volatile("" : : "r"(result));
        best = MIN(best, get_clock() - start);
        speed_wait_reference = MAX(speed_wait_reference,
                                   speed_wait(SCALE_MS));
    }
    return SPEED_LOAD_SIZE * 1000.0 / best;
}

/* The CPU time a vCPU's thread has used, the guest's code included */
static int64_t speed_cpu_ns(CPUState *cpu)
{
    thread_basic_info_data_t info;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;

    if (thread_info(pthread_mach_thread_np(cpu->thread->thread),
                    THREAD_BASIC_INFO, (thread_info_t)&info,
                    &count) != KERN_SUCCESS) {
        return 0;
    }
    return (info.user_time.seconds + info.system_time.seconds) *
           NANOSECONDS_PER_SECOND +
           (info.user_time.microseconds + info.system_time.microseconds) *
           SCALE_US;
}

/* On the vCPU's thread: wait until it is no longer ahead */
static void speed_wait_on_cpu(CPUState *cpu, run_on_cpu_data data)
{
    SpeedCPU *s = data.host_ptr;

    s->waited_ns = 0;
    if (!cpu->stop) {
        int64_t before = speed_cpu_ns(cpu);
        double core;

        bql_unlock();
        core = speed_wait(MIN(s->ahead_ns, SPEED_WAIT_MAX_NS)) /
               speed_wait_reference;
        /* Evened out: the host may interrupt a single wait */
        s->core += (core - s->core) / 8;
        bql_lock();
        s->waited_ns = speed_cpu_ns(cpu) - before;
    }
    qatomic_store_release(&s->waiting, false);
}

static void speed_prefer_fast_core(CPUState *cpu, run_on_cpu_data data)
{
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
}

static void speed_look(SpeedCPU *s)
{
    int64_t now, cpu_ns, ahead;

    if (qatomic_load_acquire(&s->waiting)) {
        return;
    }
    now = get_clock();
    cpu_ns = speed_cpu_ns(s->cpu);
    ahead = s->ahead_ns - (now - s->last_ns) +
            (cpu_ns - s->cpu_ns - s->waited_ns) * s->core * speed_ratio;
    s->last_ns = now;
    s->cpu_ns = cpu_ns;
    s->waited_ns = 0;
    s->ahead_ns = MAX(ahead, -SPEED_CREDIT_NS);
    if (ahead > 0) {
        s->waiting = true;
        async_run_on_cpu(s->cpu, speed_wait_on_cpu, RUN_ON_CPU_HOST_PTR(s));
    }
}

static void *speed_thread(void *opaque)
{
    g_autoptr(GArray) cpus = opaque;

    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    for (;;) {
        g_usleep(SPEED_TICK_NS / SCALE_US);
        for (guint i = 0; i < cpus->len; i++) {
            speed_look(&g_array_index(cpus, SpeedCPU, i));
        }
    }
    return NULL;
}

void raspi5b_speed_start(void)
{
    double speed = speed_measure();
    GArray *cpus;
    QemuThread thread;
    CPUState *cpu;

    speed_ratio = speed / SPEED_PI5;
    if (speed_ratio <= 1) {
        warn_report("raspi5b: this host's cores have %.0f%% of a Raspberry "
                    "Pi 5's speed", 100 * speed_ratio);
        return;
    }
    info_report("raspi5b: this host's cores are %.2f times as fast as a "
                "Raspberry Pi 5's (load: %.1f MB/s); holding them to its "
                "speed, unless cpu-speed=host", speed_ratio, speed);
    cpus = g_array_new(false, true, sizeof(SpeedCPU));
    CPU_FOREACH(cpu) {
        SpeedCPU s = {
            .cpu = cpu,
            .last_ns = get_clock(),
            .cpu_ns = speed_cpu_ns(cpu),
            .core = 1,
        };

        async_run_on_cpu(cpu, speed_prefer_fast_core, RUN_ON_CPU_NULL);
        g_array_append_val(cpus, s);
    }
    qemu_thread_create(&thread, "raspi5b-speed", speed_thread, cpus,
                       QEMU_THREAD_DETACHED);
}

#else

void raspi5b_speed_start(void)
{
}

#endif /* CONFIG_DARWIN */
