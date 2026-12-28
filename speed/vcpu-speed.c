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
 *   VCPU_SPEED_CONTROL  file with "SHARE PERIOD_US REFERENCE MARK", read again
 *                       five times per second. SHARE 1 means full speed;
 *                       REFERENCE 0 means a constant share. A change of any,
 *                       as of MARK, a number, ends a measurement and begins
 *                       another.
 *   VCPU_SPEED_STATUS   file with the measurement so far, written once per
 *                       second while SHARE is below 1; with ".last" after its
 *                       name, the one that ended last. Empty if it measured
 *                       nothing.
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
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <time.h>
#include <unistd.h>

#define LARGEST_SHARE 0.95 /* the rest of the period is needed to measure the speed */
#define MAX_VCPUS 64
#define NS_PER_S 1000000000LL
#define LATE_NS 100000 /* a virtual CPU that leaves the guest this late was stalled */

static struct {
    _Atomic double share, reference;
    _Atomic int64_t period_ns;
} wanted = { 1, 0, 500000 };

/* Counters of one virtual CPU, since the last change of the control file. */
static struct vcpu {
    _Alignas(128) _Atomic uint64_t periods, held, slow;
    _Atomic uint64_t lost[2]; /* by whether QEMU had it, for the work of a device */
    _Atomic int64_t longest_ns[2]; /* that was lost at once */
    _Atomic double speed_sum, share_sum;
    _Atomic int64_t due; /* what it does now is over by then; 0 if it may take its time */
    _Atomic bool in_qemu;
    hv_vcpu_exit_t *exit;
    /* Of write_status(): the counters at the start of this second, and the worst one */
    int64_t window_periods, window_bad;
    double worst;
} vcpus[MAX_VCPUS];
static long mark; /* of the measurement, from the control file */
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
            vcpus[number].exit = *exit;
            vcpu_count = number + 1; /* QEMU creates its virtual CPUs one at a time */
        }
    }
    return result;
}

/* How many periods a virtual CPU has lost that was to be ready at @due */
static uint64_t periods_lost(int64_t due, int64_t now)
{
    int64_t period = wanted.period_ns;

    return due && now > due + LATE_NS ? (now - due + period - 1) / period : 0;
}

/*
 * What the calling virtual CPU did is over, and the next, in QEMU or not, is to
 * be by @due. The periods that went by meanwhile are counted all, and not only
 * as one: also those in which nobody took it out of the guest, which ran too
 * fast in them.
 */
static void next_stage(struct vcpu *vcpu, bool in_qemu, int64_t due)
{
    int64_t now = now_ns();
    uint64_t periods = periods_lost(vcpu->due, now);

    if (periods) {
        vcpu->lost[vcpu->in_qemu] += periods;
        vcpu->periods += periods - 1; /* hold() counts the one it is in */
        if (now - vcpu->due > vcpu->longest_ns[vcpu->in_qemu])
            vcpu->longest_ns[vcpu->in_qemu] = now - vcpu->due;
    }
    vcpu->in_qemu = in_qemu;
    vcpu->due = wanted.share < 1 ? due : 0;
}

/* Whether the guest asked for a rest, or for a CPU to be switched on or off */
static bool rests(const hv_vcpu_exit_t *exit)
{
    uint32_t class = exit->exception.syndrome >> 26;

    return exit->reason == HV_EXIT_REASON_EXCEPTION &&
           (class == 0x01 /* WFI, WFE */ || class == 0x16 /* HVC */ || class == 0x17 /* SMC */);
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
    next_stage(vcpu, false, start + (int64_t)(period * (1 - share)));
    now_speed = spin(start + (int64_t)(period * (1 - share)));
    if (now_speed > 0)
        speed = speed > 0 ? speed + (now_speed - speed) / 32 : now_speed;
    if (speed > 0) {
        vcpu->periods++;
        vcpu->held++;
        vcpu->speed_sum = vcpu->speed_sum + speed;
        vcpu->share_sum = vcpu->share_sum + share;
    }
}

static hv_return_t run(hv_vcpu_t handle)
{
    static _Thread_local struct vcpu *vcpu;
    int64_t period = wanted.period_ns;
    hv_return_t result;

    for (int i = 0; !vcpu && i < vcpu_count; i++)
        if (handles[i] == handle)
            vcpu = &vcpus[i];
    if (!vcpu)
        return hv_vcpu_run(handle);
    hold(vcpu);
    next_stage(vcpu, false, (now_ns() / period + 1) * period);
    result = hv_vcpu_run(handle);
    /* QEMU does its part at once, but for a CPU that has nothing to do */
    next_stage(vcpu, true, rests(vcpu->exit) ? 0 : now_ns());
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

/*
 * The measurement since the last change of the control file. The worst second
 * is of the CPU that lost most of one, as "too slow" or stalled: an average
 * hides what a program with a deadline does not forgive. What QEMU's devices took
 * is told apart, and is not in it: that is no doing of this host's, and a guest
 * that loses it is not faster for that.
 */
static void write_status(const char *path, const char *suffix)
{
    uint64_t periods = 0, held = 0, slow = 0, lost[2] = { 0 };
    double speed = 0, share = 0, worst = 0;
    int64_t longest[2] = { 0 }, now = now_ns();
    char name[1024], partial[1032];
    FILE *file;

    for (int i = 0; i < vcpu_count; i++) {
        struct vcpu *vcpu = &vcpus[i];
        int64_t all = vcpu->periods, bad = vcpu->slow + vcpu->lost[0];
        /* Read after those, as next_stage() writes it: a stall that ends now counts once */
        int64_t due = vcpu->due;
        int64_t more = periods_lost(due, now); /* one that is stalled still */
        /* Of a CPU that rested, or of less than a second, as of a whole one */
        int64_t whole = NS_PER_S / wanted.period_ns;

        all += more;
        if (!vcpu->in_qemu)
            bad += more;
        vcpu->worst = MAX(vcpu->worst, MIN(100, 100.0 * (bad - vcpu->window_bad) /
                                                    MAX(all - vcpu->window_periods, whole)));
        vcpu->window_periods = all;
        vcpu->window_bad = bad;
        worst = MAX(worst, vcpu->worst);
        for (int q = 0; q < 2; q++) {
            lost[q] += vcpu->lost[q];
            longest[q] = MAX(longest[q], vcpu->longest_ns[q]);
        }
        if (more) {
            lost[vcpu->in_qemu] += more;
            longest[vcpu->in_qemu] = MAX(longest[vcpu->in_qemu], now - due);
        }
        periods += all;
        slow += vcpu->slow;
        held += vcpu->held;
        speed += vcpu->speed_sum;
        share += vcpu->share_sum;
    }
    snprintf(name, sizeof(name), "%s%s", path, suffix);
    snprintf(partial, sizeof(partial), "%s.new", name);
    file = fopen(partial, "w");
    if (!file)
        return;
    if (held)
        fprintf(file,
                "speed=%.1f\nshare=%.3f\ntoo_slow_percent=%.2f\nstalled_percent=%.2f\n"
                "worst_second_percent=%.2f\nlongest_stall_ms=%.2f\n"
                "devices_percent=%.2f\nlongest_device_ms=%.2f\n",
                speed / held, share / held, 100.0 * slow / periods,
                100.0 * lost[0] / periods, worst, longest[0] / 1e6,
                100.0 * lost[1] / periods, longest[1] / 1e6);
    fclose(file);
    rename(partial, name);
}

static void read_control(const char *path, const char *status)
{
    double share, reference;
    long period_us, new_mark = 0;
    FILE *file = fopen(path, "r");
    int count;

    if (!file)
        return;
    count = fscanf(file, "%lf %ld %lf %ld", &share, &period_us, &reference, &new_mark);
    fclose(file);
    if (count < 3 || share < 0.05 || share > 1 || period_us < 100 || period_us > 100000 ||
        reference < 0 ||
        (share == wanted.share && reference == wanted.reference && new_mark == mark &&
         period_us * 1000 == wanted.period_ns))
        return;
    if (status)
        write_status(status, ".last");
    mark = new_mark;
    wanted.share = share;
    wanted.reference = reference;
    wanted.period_ns = period_us * 1000;
    for (int i = 0; i < vcpu_count; i++) {
        struct vcpu *vcpu = &vcpus[i];

        vcpu->periods = vcpu->held = vcpu->slow = 0;
        vcpu->speed_sum = vcpu->share_sum = 0;
        for (int q = 0; q < 2; q++)
            vcpu->lost[q] = vcpu->longest_ns[q] = 0;
        vcpu->window_periods = vcpu->window_bad = 0;
        vcpu->worst = 0;
    }
}

static void *follow_files(void *unused)
{
    const char *control = getenv("VCPU_SPEED_CONTROL"), *status = getenv("VCPU_SPEED_STATUS");

    (void)unused;
    pthread_setname_np("vcpu-speed files");
    for (unsigned turn = 0;; turn++) {
        if (control)
            read_control(control, status);
        if (status && turn % 5 == 0 && wanted.share < 1)
            write_status(status, "");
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
