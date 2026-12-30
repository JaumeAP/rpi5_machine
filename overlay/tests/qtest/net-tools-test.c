/*
 * QTest for the PTP grandmaster, the impairment and the recorder of a
 * network
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * What is expected follows from the properties a test sets and from IEEE
 * 1588-2019. The network is a hub with nothing else on it, and the recorder
 * is next to the guest's interface, so the guest has nothing to do; what it
 * sends is in rp1-ptp-test.
 */

#include "qemu/osdep.h"
#include <math.h>
#include "libqtest.h"
#include "qobject/qdict.h"

#define PI5 "-machine raspi5b -m 1G -netdev hubport,hubid=0,id=net " \
            "-net nic,netdev=net "

#define SECOND          1000000000LL
#define MILLISECOND     1000000LL
#define TAI_2026        1767225637LL

typedef struct Message {
    int64_t when;
    char direction[12];
    char type[24];
    unsigned domain;
    char source[24];
    unsigned sequence;
    double correction;
    int64_t sec;
    int64_t ns;
    char rest[160];
} Message;

static char *temp_file(void)
{
    char *name;
    int fd = g_file_open_tmp("net-tools-XXXXXX", &name, NULL);

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    return name;
}

/* The messages of type @type, or all, that a recorder wrote; its file goes */
static GArray *messages(char *name, const char *type)
{
    GArray *all = g_array_new(false, true, sizeof(Message));
    g_autofree char *text = NULL;
    g_auto(GStrv) lines = NULL;

    g_assert_true(g_file_get_contents(name, &text, NULL, NULL));
    unlink(name);
    g_free(name);
    lines = g_strsplit(text, "\n", 0);
    for (int i = 0; lines[i] && *lines[i]; i++) {
        Message m = { };

        g_assert_cmpint(sscanf(lines[i], "%" SCNd64 " %11s %23s %u %23s %u %lf "
                               "%" SCNd64 ".%" SCNd64 " %159[^\n]",
                               &m.when, m.direction, m.type, &m.domain,
                               m.source, &m.sequence, &m.correction, &m.sec,
                               &m.ns, m.rest), >=, 9);
        if (!type || g_str_equal(type, m.type)) {
            g_array_append_val(all, m);
        }
    }
    return all;
}

static GArray *record(const char *args, const char *type, int64_t ns)
{
    char *name = temp_file();
    QTestState *qts = qtest_initf(PI5 "%s -device ptp-recorder,netdev=net,"
                                  "file=%s", args, name);

    qtest_clock_step(qts, ns);
    qtest_quit(qts);
    return messages(name, type);
}

static Message *message(GArray *all, unsigned i)
{
    g_assert_cmpuint(i, <, all->len);
    return &g_array_index(all, Message, i);
}

/* A perfect clock, two steps: the defaults */
static void test_master(void)
{
    g_autoptr(GArray) all = record("-device ptp-master,netdev=net,domain=7",
                                   NULL, 4 * SECOND + 500 * MILLISECOND);
    unsigned syncs = 0, follow_ups = 0, announces = 0;

    for (int i = 0; i < all->len; i++) {
        Message *m = message(all, i);

        g_assert_cmpstr(m->direction, ==, "to-guest");
        g_assert_cmpuint(m->domain, ==, 7);
        /* 02:00:00:15:88:01 as an EUI-64 */
        g_assert_cmpstr(m->source, ==, "020000fffe158801-1");
        g_assert_cmpfloat(m->correction, ==, 0);
        if (g_str_equal(m->type, "Sync")) {
            g_assert_cmpint(m->when, ==, (syncs + 1) * SECOND);
            g_assert_cmpuint(m->sequence, ==, syncs++);
        } else if (g_str_equal(m->type, "Follow_Up")) {
            /* When the Sync left */
            g_assert_cmpuint(m->sequence, ==, follow_ups);
            g_assert_cmpint(m->sec, ==, TAI_2026 + ++follow_ups);
            g_assert_cmpint(m->ns, ==, 0);
        } else {
            g_assert_cmpstr(m->type, ==, "Announce");
            g_assert_cmpstr(m->rest, ==, "grandmaster=020000fffe158801 "
                            "priority1=128 class=6 priority2=128 steps=0");
            announces++;
        }
    }
    g_assert_cmpuint(syncs, ==, 4);
    g_assert_cmpuint(follow_ups, ==, 4);
    g_assert_cmpuint(announces, ==, 2);
}

/*
 * One step, eight times a second and 12.5 ppm fast: each Sync carries 12500
 * ns more than has gone for each second; the clock shows multiples of 8 ns
 */
static void test_master_error(void)
{
    g_autoptr(GArray) all = record("-device ptp-master,netdev=net,one-step=on,"
        "log-sync=-3,error-ppt=12500000,time=100,time-ns=5,vlan=30,"
        "transport=l2", "Sync", 100 * SECOND);

    g_assert_cmpuint(all->len, ==, 793);
    for (int i = 0; i < all->len; i++) {
        Message *m = message(all, i);
        int64_t shown = (m->sec - 100) * SECOND + m->ns - 5;
        int64_t ideal = m->when + m->when / 80000;

        g_assert_cmpint(m->when, ==, SECOND + i * SECOND / 8);
        g_assert_cmpint(shown, <=, ideal);
        g_assert_cmpint(shown, >, ideal - 9);
        g_assert_cmpstr(m->rest, ==, "vlan=30");
    }
}

static void test_master_control(void)
{
    char *name = temp_file();
    g_autoptr(GArray) all = NULL;
    QTestState *qts = qtest_initf(PI5 "-device ptp-master,netdev=net,id=gm "
                                  "-device ptp-recorder,netdev=net,file=%s",
                                  name);

    qtest_clock_step(qts, SECOND + 500 * MILLISECOND);
    qtest_qmp_assert_success(qts, "{ 'execute': 'qom-set', 'arguments': {"
        "'path': '/machine/peripheral/gm', 'property': 'step-ns',"
        "'value': -3000000000 }}");
    qtest_clock_step(qts, SECOND);
    qtest_qmp_assert_success(qts, "{ 'execute': 'qom-set', 'arguments': {"
        "'path': '/machine/peripheral/gm', 'property': 'enabled',"
        "'value': false }}");
    qtest_clock_step(qts, 5 * SECOND);
    qtest_quit(qts);

    all = messages(name, "Follow_Up");
    g_assert_cmpuint(all->len, ==, 2);
    g_assert_cmpint(message(all, 0)->sec, ==, TAI_2026 + 1);
    g_assert_cmpint(message(all, 1)->sec, ==, TAI_2026 + 2 - 3);
}

/* The rate of 12800 Syncs, 128 a second, with the impairment @args */
#define MANY            12800
static GArray *impaired(const char *args)
{
    g_autofree char *all = g_strdup_printf(
        "-device ptp-master,netdev=net,log-sync=-7,one-step=on "
        "-device net-impair,netdev=net,%s", args);

    /* The last is out, and there is time for it to arrive */
    return record(all, "Sync", SECOND + 99 * SECOND + 999 * MILLISECOND);
}

static int64_t sent_at(Message *m)
{
    return (m->sec - TAI_2026) * SECOND + m->ns;
}

/* A hundredth, +- 5 times sqrt(12800 * 0.01 * 0.99) = 11.3 */
static void assert_hundredth(int count)
{
    g_assert_cmpint(count, >, 128 - 57);
    g_assert_cmpint(count, <, 128 + 57);
}

static void test_impair_loss(void)
{
    g_autoptr(GArray) all = impaired("loss-ppm=10000,delay=250000");
    g_autoptr(GArray) other = impaired("loss-ppm=1000000,direction=from-guest");

    assert_hundredth(MANY - all->len);
    for (int i = 0; i < all->len; i++) {
        /* A Sync carries when it left, in steps of 8 ns */
        int64_t late = message(all, i)->when - sent_at(message(all, i));

        g_assert_cmpint(late, >=, 250000);
        g_assert_cmpint(late, <, 250000 + 8);
    }
    /* The other way: nothing happens to these */
    g_assert_cmpuint(other->len, ==, MANY);
    g_assert_cmpint(message(other, 0)->when, ==, SECOND);
}

static void test_impair_duplicate(void)
{
    g_autoptr(GArray) all = impaired("duplicate-ppm=10000");
    int twice = 0;

    for (int i = 1; i < all->len; i++) {
        if (message(all, i)->sequence == message(all, i - 1)->sequence) {
            g_assert_cmpint(message(all, i)->when, ==,
                            message(all, i - 1)->when);
            twice++;
        }
    }
    g_assert_cmpuint(all->len, ==, MANY + twice);
    assert_hundredth(twice);
}

/* Held for 10 ms, a frame is overtaken by the next, 7.8 ms after it */
static void test_impair_reorder(void)
{
    g_autoptr(GArray) all = impaired("reorder-ppm=10000,"
                                     "reorder-delay=10000000");
    int late = 0;

    g_assert_cmpuint(all->len, ==, MANY);
    for (int i = 1; i < all->len; i++) {
        if (message(all, i)->sequence < message(all, i - 1)->sequence) {
            g_assert_cmpint(message(all, i)->when -
                            sent_at(message(all, i)) - 10 * MILLISECOND, <, 8);
            late++;
        }
    }
    /* When two in a row are, they stay in order: a hundredth of them */
    assert_hundredth(late);
}

/* Jitter alone keeps the order, and has the deviation it is told */
static void test_impair_jitter(void)
{
    g_autoptr(GArray) all = impaired("delay=1000000,jitter=100000");
    double sum = 0, squares = 0, mean;

    g_assert_cmpuint(all->len, ==, MANY);
    for (int i = 0; i < all->len; i++) {
        double off = message(all, i)->when - sent_at(message(all, i));

        g_assert_cmpuint(message(all, i)->sequence, ==, i);
        sum += off;
        squares += off * off;
    }
    mean = sum / MANY;
    /* 100000 / sqrt(12800) = 884, and / sqrt(2) 625, times 5 */
    g_assert_cmpfloat(fabs(mean - 1000000), <, 4420 + 8);
    g_assert_cmpfloat(fabs(sqrt(squares / MANY - mean * mean) - 100000), <,
                      3125);
}

/* Even when it is more than what is between two frames, 7.8 ms */
static void test_impair_order(void)
{
    g_autoptr(GArray) all = impaired("delay=50000000,jitter=10000000");

    g_assert_cmpuint(all->len, >, MANY - 20);
    for (int i = 0; i < all->len; i++) {
        g_assert_cmpuint(message(all, i)->sequence, ==, i);
    }
}

/*
 * One frame under way for 100 ms, 12.8 times what is between two Syncs: the
 * 13th after one is the next to pass, unless an Announce came before it
 */
static void test_impair_limit(void)
{
    g_autoptr(GArray) all = impaired("delay=100000000,limit=1");
    int next = 0;

    for (int i = 1; i < all->len; i++) {
        int gap = message(all, i)->sequence - message(all, i - 1)->sequence;

        g_assert_cmpint(gap, >=, 13);
        g_assert_cmpint(gap, <=, 26);
        next += gap == 13;
    }
    /* An Announce comes every 2 s, and at most one gap is longer for it */
    g_assert_cmpint(next, >=, all->len - 1 - 51);
    g_assert_cmpint(all->len, >, MANY / 13 - 52);
}

/* All may change at any time, and what happened is counted */
static void test_impair_control(void)
{
    char *name = temp_file();
    g_autoptr(GArray) all = NULL;
    QDict *rsp;
    QTestState *qts = qtest_initf(PI5 "-device ptp-master,netdev=net "
        "-device net-impair,netdev=net,id=impair "
        "-device ptp-recorder,netdev=net,file=%s", name);

    qtest_clock_step(qts, SECOND + 500 * MILLISECOND);
    qtest_qmp_assert_success(qts, "{ 'execute': 'qom-set', 'arguments': {"
        "'path': '/machine/peripheral/impair', 'property': 'loss-ppm',"
        "'value': 1000000 }}");
    qtest_clock_step(qts, 2 * SECOND);
    qtest_qmp_assert_success(qts, "{ 'execute': 'qom-set', 'arguments': {"
        "'path': '/machine/peripheral/impair', 'property': 'loss-ppm',"
        "'value': 0 }}");
    qtest_clock_step(qts, SECOND);
    rsp = qtest_qmp(qts, "{ 'execute': 'qom-get', 'arguments': {"
        "'path': '/machine/peripheral/impair', 'property': 'lost' }}");
    /* Two Syncs, two Follow_Ups and an Announce, just before 3 s */
    g_assert_cmpint(qdict_get_int(rsp, "return"), ==, 5);
    qobject_unref(rsp);
    qtest_quit(qts);

    all = messages(name, "Sync");
    g_assert_cmpuint(all->len, ==, 2);
    g_assert_cmpuint(message(all, 0)->sequence, ==, 0);
    g_assert_cmpuint(message(all, 1)->sequence, ==, 3);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/net-tools/master", test_master);
    qtest_add_func("/net-tools/master/error", test_master_error);
    qtest_add_func("/net-tools/master/control", test_master_control);
    qtest_add_func("/net-tools/impair/loss", test_impair_loss);
    qtest_add_func("/net-tools/impair/duplicate", test_impair_duplicate);
    qtest_add_func("/net-tools/impair/reorder", test_impair_reorder);
    qtest_add_func("/net-tools/impair/jitter", test_impair_jitter);
    qtest_add_func("/net-tools/impair/order", test_impair_order);
    qtest_add_func("/net-tools/impair/limit", test_impair_limit);
    qtest_add_func("/net-tools/impair/control", test_impair_control);
    return g_test_run();
}
