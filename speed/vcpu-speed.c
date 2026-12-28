/*
 * Slow the virtual CPUs of a QEMU process down to the speed of another
 * processor. Loaded with DYLD_INSERT_LIBRARIES into any QEMU that uses
 * Hypervisor.framework; neither QEMU nor the guest is changed.
 *
 * Time is divided into periods, aligned on all virtual CPUs. At the start of
 * each one, every virtual CPU is taken out of the guest and held for a part of
 * the period; the rest, SHARE, is for the guest. To the guest this is a slower
 * processor: interrupt handlers and the kernel are slowed down too.
 * The periods are aligned because otherwise the guest's scheduler would move a
 * waiting task to a virtual CPU that is not held, and it would escape.
 *
 * macOS moves the threads between fast and slow cores and changes their clock.
 * So a held CPU runs a fixed calculation and measures its speed, and with a
 * REFERENCE speed the share follows it: SHARE * REFERENCE / speed.
 *
 * The virtual CPUs also get a fixed priority above ordinary programs, as any
 * user's process may ask for. Without it a loaded Mac stalls them for tens of
 * milliseconds.
 *
 * Environment:
 *   VCPU_SPEED_CONTROL  file with "SHARE PERIOD_US REFERENCE", read again five
 *                       times per second. SHARE 1 means full speed; REFERENCE 0
 *                       means a constant share.
 *   VCPU_SPEED_STATUS   file written once per second while SHARE is below 1.
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <Hypervisor/Hypervisor.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define LARGEST_SHARE 0.95 /* the rest of the period is needed to measure the speed */
#define MAX_VCPUS 64
#define LATE_NS 100000 /* a virtual CPU that leaves the guest this late was stalled */

static struct {
    _Atomic double share, reference;
    _Atomic int64_t period_ns;
} wanted = { 1, 0, 500000 };

/* Counters of one virtual CPU, since the last change of the control file. */
static struct vcpu {
    _Alignas(128) _Atomic uint64_t periods, slow, stalled;
    _Atomic double speed_sum, share_sum;
} vcpus[MAX_VCPUS];
static _Atomic int vcpu_count;
static _Atomic hv_vcpu_t handles[MAX_VCPUS];

static int64_t now_ns(void)
{
    return (int64_t)clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

/* Calculate until the given time; the result is the speed in steps per microsecond. */
static double spin(int64_t until)
{
    static _Thread_local uint64_t value = 1;
    int64_t begin = now_ns(), now = begin;
    uint64_t steps = 0;

    while (now < until) {
        for (int i = 0; i < 32; i++) {
            value = value * 6364136223846793005ULL + 1442695040888963407ULL;
            __asm__ volatile("" : "+r"(value));
        }
        steps += 32;
        now = now_ns();
    }
    return now > begin + 1000 ? steps * 1000.0 / (now - begin) : 0;
}

static hv_return_t create(hv_vcpu_t *handle, hv_vcpu_exit_t **exit, hv_vcpu_config_t config)
{
    hv_return_t result = hv_vcpu_create(handle, exit, config);

    if (result == HV_SUCCESS) {
        struct sched_param priority = { .sched_priority = sched_get_priority_max(SCHED_RR) };
        int number = vcpu_count;

        pthread_setschedparam(pthread_self(), SCHED_RR, &priority);
        if (number < MAX_VCPUS) {
            handles[number] = *handle;
            vcpu_count = number + 1; /* QEMU creates its virtual CPUs one at a time */
        }
    }
    return result;
}

/* Hold the calling virtual CPU if the held part of this period is not over. */
static void hold(struct vcpu *vcpu)
{
    static _Thread_local double speed;
    static _Thread_local int64_t held_period;
    double share = wanted.share, reference = wanted.reference, now_speed;
    int64_t period = wanted.period_ns, now = now_ns(), start = now / period * period;

    if (share >= 1 || start == held_period)
        return;
    held_period = start;
    if (reference > 0 && speed > 0)
        share = share * reference / speed;
    vcpu->slow += share > LARGEST_SHARE;
    if (share > LARGEST_SHARE)
        share = LARGEST_SHARE;
    now_speed = spin(start + (int64_t)(period * (1 - share)));
    if (now_speed > 0)
        speed = speed > 0 ? speed + (now_speed - speed) / 32 : now_speed;
    if (speed > 0) {
        vcpu->periods++;
        vcpu->speed_sum = vcpu->speed_sum + speed;
        vcpu->share_sum = vcpu->share_sum + share;
    }
}

static hv_return_t run(hv_vcpu_t handle)
{
    static _Thread_local struct vcpu *vcpu;
    int64_t begin, period = wanted.period_ns;
    hv_return_t result;

    for (int i = 0; !vcpu && i < vcpu_count; i++)
        if (handles[i] == handle)
            vcpu = &vcpus[i];
    if (!vcpu)
        return hv_vcpu_run(handle);
    hold(vcpu);
    begin = now_ns();
    result = hv_vcpu_run(handle);
    if (wanted.share < 1 && now_ns() > (begin / period + 1) * period + LATE_NS)
        vcpu->stalled++;
    return result;
}

#define INTERPOSE(replacement, original) \
    __attribute__((used, section("__DATA,__interpose"))) static const void *const \
        interpose_##original[2] = { (const void *)replacement, (const void *)original }
INTERPOSE(create, hv_vcpu_create);
INTERPOSE(run, hv_vcpu_run);

static uint32_t mach_time(int64_t ns)
{
    mach_timebase_info_data_t base;

    mach_timebase_info(&base);
    return (uint32_t)(ns * base.denom / base.numer);
}

/* Takes every virtual CPU out of the guest at the start of each period. */
static void *kick(void *unused)
{
    thread_time_constraint_policy_data_t policy = {
        .period = mach_time(500000), .computation = mach_time(50000),
        .constraint = mach_time(100000), .preemptible = 1
    };
    mach_timebase_info_data_t base;

    (void)unused;
    pthread_setname_np("vcpu-speed kick");
    thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY,
                      (thread_policy_t)&policy, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    mach_timebase_info(&base);
    for (;;) {
        hv_vcpu_t running[MAX_VCPUS];
        int64_t period = wanted.period_ns, next;
        int count = vcpu_count;

        if (wanted.share >= 1) {
            usleep(100000);
            continue;
        }
        next = (now_ns() / period + 1) * period;
        mach_wait_until((uint64_t)next * base.denom / base.numer);
        for (int i = 0; i < count; i++)
            running[i] = handles[i];
        if (count)
            hv_vcpus_exit(running, (uint32_t)count);
    }
    return NULL;
}

static void read_control(const char *path)
{
    double share, reference;
    long period_us;
    FILE *file = fopen(path, "r");

    if (!file)
        return;
    if (fscanf(file, "%lf %ld %lf", &share, &period_us, &reference) == 3 && share >= 0.05 &&
        share <= 1 && period_us >= 100 && period_us <= 100000 && reference >= 0 &&
        (share != wanted.share || reference != wanted.reference ||
         period_us * 1000 != wanted.period_ns)) {
        wanted.share = share;
        wanted.reference = reference;
        wanted.period_ns = period_us * 1000;
        for (int i = 0; i < vcpu_count; i++) {
            vcpus[i].periods = vcpus[i].slow = vcpus[i].stalled = 0;
            vcpus[i].speed_sum = vcpus[i].share_sum = 0;
        }
    }
    fclose(file);
}

static void write_status(const char *path)
{
    uint64_t periods = 0, slow = 0, stalled = 0;
    double speed = 0, share = 0;
    FILE *file;

    for (int i = 0; i < vcpu_count; i++) {
        periods += vcpus[i].periods;
        slow += vcpus[i].slow;
        stalled += vcpus[i].stalled;
        speed += vcpus[i].speed_sum;
        share += vcpus[i].share_sum;
    }
    if (!periods || !(file = fopen(path, "w")))
        return;
    fprintf(file, "speed=%.1f\nshare=%.3f\ntoo_slow_percent=%.2f\nstalled_percent=%.2f\n",
            speed / periods, share / periods, 100.0 * slow / periods, 100.0 * stalled / periods);
    fclose(file);
}

static void *follow_files(void *unused)
{
    const char *control = getenv("VCPU_SPEED_CONTROL"), *status = getenv("VCPU_SPEED_STATUS");

    (void)unused;
    pthread_setname_np("vcpu-speed files");
    for (unsigned turn = 0;; turn++) {
        if (control)
            read_control(control);
        if (status && turn % 5 == 0 && wanted.share < 1)
            write_status(status);
        usleep(200000);
    }
    return NULL;
}

__attribute__((constructor)) static void begin(void)
{
    pthread_t thread;

    unsetenv("DYLD_INSERT_LIBRARIES"); /* for the programs that QEMU starts */
    if (pthread_create(&thread, NULL, kick, NULL) ||
        pthread_create(&thread, NULL, follow_files, NULL))
        fprintf(stderr, "vcpu-speed: no thread, the speed is not limited\n");
}
