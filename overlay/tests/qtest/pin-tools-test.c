/*
 * QTest for the pulse source, the recorder and the wire of a Raspberry Pi's
 * pins
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * What is expected follows from the properties a test sets: the times of an
 * ideal clock, and of the errors the statistics their names promise.
 */

#include "qemu/osdep.h"
#include <math.h>
#include "libqtest.h"
#include "qobject/qdict.h"

#define PI5             "-machine raspi5b -m 1G "
#define CM5             "-machine raspi-cm5 -m 1G "

#define SECOND          1000000000LL
#define MILLISECOND     1000000LL

typedef struct Edge {
    int64_t when;
    char pin[16];
    int level;
} Edge;

/* Start a machine with the devices of @args and a recorder of @pins */
static QTestState *record_start(const char *machine, const char *args,
                                const char *pins, char **name)
{
    int fd = g_file_open_tmp("pin-tools-XXXXXX", name, NULL);

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    return qtest_initf("%s -device pin-recorder,file=%s,pins=%s %s", machine,
                       *name, pins, args);
}

/* End it: what it recorded */
static GArray *record_end(QTestState *qts, const char *name)
{
    GArray *edges = g_array_new(false, false, sizeof(Edge));
    g_autofree char *text = NULL;
    g_auto(GStrv) lines = NULL;

    qtest_quit(qts);
    g_assert_true(g_file_get_contents(name, &text, NULL, NULL));
    unlink(name);
    lines = g_strsplit(text, "\n", 0);
    for (int i = 0; lines[i] && *lines[i]; i++) {
        Edge edge;

        g_assert_cmpint(sscanf(lines[i], "%" SCNd64 " %15s %d", &edge.when,
                               edge.pin, &edge.level), ==, 3);
        g_array_append_val(edges, edge);
    }
    return edges;
}

/* All of it, with a run of @ns between */
static GArray *record(const char *machine, const char *args, const char *pins,
                      int64_t ns)
{
    g_autofree char *name = NULL;
    QTestState *qts = record_start(machine, args, pins, &name);

    qtest_clock_step(qts, ns);
    return record_end(qts, name);
}

static void assert_edge(GArray *edges, unsigned i, int64_t when,
                        const char *pin, int level)
{
    Edge *edge = &g_array_index(edges, Edge, i);

    g_assert_cmpuint(i, <, edges->len);
    g_assert_cmpint(edge->when, ==, when);
    g_assert_cmpstr(edge->pin, ==, pin);
    g_assert_cmpint(edge->level, ==, level);
}

/* The rising edges, less the levels at the start */
static GArray *rises(GArray *edges)
{
    GArray *times = g_array_new(false, false, sizeof(int64_t));

    for (unsigned i = 1; i < edges->len; i++) {
        if (g_array_index(edges, Edge, i).level) {
            g_array_append_val(times, g_array_index(edges, Edge, i).when);
        }
    }
    return times;
}

static double deviation(const double *v, unsigned n)
{
    double sum = 0, squares = 0;

    for (unsigned i = 0; i < n; i++) {
        sum += v[i];
        squares += v[i] * v[i];
    }
    return sqrt(squares / n - sum / n * (sum / n));
}

static void test_wire(void)
{
    g_autoptr(GArray) edges = record(PI5,
        "-device pulse-source,pin=GPIO17,period=1000000,width=250007,"
        "offset=2000003 -device pin-wire,from=GPIO17,to=GPIO22",
        "GPIO17:GPIO22", 4 * MILLISECOND);

    /* Two levels, and four edges of two pins */
    g_assert_cmpuint(edges->len, ==, 2 + 2 * 4);
    assert_edge(edges, 0, 0, "GPIO17", 0);
    assert_edge(edges, 1, 0, "GPIO22", 0);
    for (int i = 0; i < 2; i++) {
        int64_t rise = 2000003 + i * MILLISECOND;

        for (int level = 1; level >= 0; level--) {
            int64_t when = level ? rise : rise + 250007;
            unsigned at = 2 + 4 * i + 2 * !level;
            bool first = g_str_equal(g_array_index(edges, Edge, at).pin,
                                     "GPIO17");

            assert_edge(edges, at + !first, when, "GPIO17", level);
            assert_edge(edges, at + first, when, "GPIO22", level);
        }
    }
}

/* SYNC_OUT, which is a pin of the PHY */
static void test_sync_out(void)
{
    g_autoptr(GArray) edges = record(CM5,
        "-device pulse-source,pin=SYNC_OUT", "SYNC_OUT",
        1500 * MILLISECOND);

    g_assert_cmpuint(edges->len, ==, 3);
    assert_edge(edges, 0, 0, "SYNC_OUT", 0);
    assert_edge(edges, 1, SECOND, "SYNC_OUT", 1);
    assert_edge(edges, 2, SECOND + 100000, "SYNC_OUT", 0);
}

/* A clock that is e too fast shows n seconds after n / (1 + e) of them */
static void test_frequency(void)
{
    /* 1 ppm; and 1000, for which 1 - e would be 1 us off after a second */
    const int64_t ppts[] = { 1000000, 1000000000, -1000000000 };

    for (int n = 0; n < ARRAY_SIZE(ppts); n++) {
        g_autofree char *args = g_strdup_printf(
            "-device pulse-source,pin=GPIO4,error-ppt=%" PRId64, ppts[n]);
        g_autoptr(GArray) edges = record(PI5, args, "GPIO4",
                                         101 * SECOND + 500 * MILLISECOND);
        g_autoptr(GArray) times = rises(edges);

        g_assert_cmpuint(times->len, ==, 101);
        for (int i = 0; i < times->len; i++) {
            double after = i * 1e9 / (1 + ppts[n] * 1e-12);

            g_assert_cmpfloat(fabs(g_array_index(times, int64_t, i) - SECOND -
                                   after), <, 1);
        }
    }
}

/* The error may change at any time, and pulses stop, while the machine runs */
static void test_control(void)
{
    QTestState *qts = qtest_init(PI5
        "-device pulse-source,id=gps,pin=GPIO4,period=1000000");
    QDict *rsp;

    qtest_clock_step(qts, SECOND + 10 * MILLISECOND);
    rsp = qtest_qmp(qts, "{ 'execute': 'qom-get', 'arguments': {"
                    "'path': '/machine/peripheral/gps', 'property': 'sent' }}");
    /* The first at a second, and one for each of ten milliseconds */
    g_assert_cmpint(qdict_get_int(rsp, "return"), ==, 11);
    qobject_unref(rsp);

    qtest_qmp_assert_success(qts, "{ 'execute': 'qom-set', 'arguments': {"
        "'path': '/machine/peripheral/gps', 'property': 'enabled',"
        "'value': false }}");
    qtest_clock_step(qts, 100 * MILLISECOND);
    rsp = qtest_qmp(qts, "{ 'execute': 'qom-get', 'arguments': {"
                    "'path': '/machine/peripheral/gps', 'property': 'sent' }}");
    g_assert_cmpint(qdict_get_int(rsp, "return"), ==, 11);
    qobject_unref(rsp);
    qtest_quit(qts);
}

static void set_source(QTestState *qts, const char *property, int64_t value)
{
    qtest_qmp_assert_success(qts, "{ 'execute': 'qom-set', 'arguments': {"
        "'path': '/machine/peripheral/gps', 'property': %s, 'value': %" PRId64
        " }}", property, value);
}

/*
 * The clock goes on while the pulses are off, at the frequency it has: 1000
 * ppm fast, each period makes the next pulse 999.001 ns earlier. At 100.5 ms
 * the next is number 101, and the period after it is under way, so those from
 * 102 on, at the nominal frequency again, are all 101898 ns early.
 */
static void test_off(void)
{
    g_autofree char *name = NULL;
    g_autoptr(GArray) edges = NULL;
    QTestState *qts = record_start(PI5,
        "-device pulse-source,id=gps,pin=GPIO4,period=1000000,"
        "error-ppt=1000000000", "GPIO4", &name);

    qtest_clock_step(qts, SECOND + MILLISECOND / 2);
    qtest_qmp_assert_success(qts, "{ 'execute': 'qom-set', 'arguments': {"
        "'path': '/machine/peripheral/gps', 'property': 'enabled',"
        "'value': false }}");
    qtest_clock_step(qts, 100 * MILLISECOND);
    set_source(qts, "error-ppt", 0);
    qtest_clock_step(qts, 100 * MILLISECOND);
    qtest_qmp_assert_success(qts, "{ 'execute': 'qom-set', 'arguments': {"
        "'path': '/machine/peripheral/gps', 'property': 'enabled',"
        "'value': true }}");
    qtest_clock_step(qts, 2 * MILLISECOND);
    edges = record_end(qts, name);

    g_assert_cmpuint(edges->len, ==, 1 + 2 * 3);
    assert_edge(edges, 1, SECOND, "GPIO4", 1);
    for (int i = 0; i < 2; i++) {
        int64_t rise = SECOND + (201 + i) * MILLISECOND - 101898;

        assert_edge(edges, 3 + 2 * i, rise, "GPIO4", 1);
        assert_edge(edges, 4 + 2 * i, rise + 100000, "GPIO4", 0);
    }
}

static void test_jitter(void)
{
    g_autoptr(GArray) edges = record(PI5,
        "-device pulse-source,pin=GPIO4,period=1000000,jitter=500,"
        "missing-ppm=100000,seed=7", "GPIO4", 11 * SECOND);
    g_autoptr(GArray) times = rises(edges);
    g_autofree double *off = g_new(double, times->len);
    int64_t mean = 0;

    /* Nine tenths of 10000, +- 5 times sqrt(10000 * 0.1 * 0.9) = 30 */
    g_assert_cmpint(times->len, >, 9000 - 150);
    g_assert_cmpint(times->len, <, 9000 + 150);

    /* Each is off its own millisecond: no error adds up */
    for (int i = 0; i < times->len; i++) {
        int64_t when = g_array_index(times, int64_t, i);
        int64_t ms = (when + MILLISECOND / 2) / MILLISECOND;

        off[i] = when - ms * MILLISECOND;
        mean += off[i];
    }
    /* 500 / sqrt(9000) = 5.3, and 500 / sqrt(2 * 9000) = 3.7, times 5 */
    g_assert_cmpint(llabs(mean / (int64_t)times->len), <, 27);
    g_assert_cmpfloat(fabs(deviation(off, times->len) - 500), <, 19);
}

/*
 * The frequency walks: the phase's second differences are independent, of
 * the period times the step of a second, 1000 s * 10^-12 * 10^6 = 1000 ns
 */
static void test_wander(void)
{
    const char *args = "-device pulse-source,pin=GPIO4,wander-ppt=1000000";
    g_autoptr(GArray) edges = record(PI5, args, "GPIO4", 2002 * SECOND);
    g_autoptr(GArray) again = record(PI5, args, "GPIO4", 2002 * SECOND);
    g_autoptr(GArray) times = rises(edges);
    g_autofree double *off = g_new(double, 2000);

    g_assert_cmpint(times->len, >=, 2002);
    for (int i = 0; i < 2000; i++) {
        off[i] = g_array_index(times, int64_t, i) -
                 2 * g_array_index(times, int64_t, i + 1) +
                 g_array_index(times, int64_t, i + 2);
    }
    /* 1000 / sqrt(2 * 2000) = 16, times 5 */
    g_assert_cmpfloat(fabs(deviation(off, 2000) - 1000), <, 80);

    /* The same seed gives the same pulses */
    g_assert_cmpuint(edges->len, ==, again->len);
    for (int i = 0; i < edges->len; i++) {
        g_assert_cmpint(g_array_index(edges, Edge, i).when, ==,
                        g_array_index(again, Edge, i).when);
    }
}

/*
 * When what is behind the file does not take more, here because nobody reads
 * a pipe any longer, the recorder says that it failed; and it ends there, as
 * the hole would not show if it went on
 */
static void test_failed(void)
{
    g_autofree char *name = NULL;
    char buf[4096];
    QTestState *qts;
    QDict *rsp;
    int reader;
    int fd = g_file_open_tmp("pin-tools-XXXXXX", &name, NULL);

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    unlink(name);
    g_assert_cmpint(mkfifo(name, 0600), ==, 0);
    /* QEMU must not get it too */
    reader = open(name, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    g_assert_cmpint(reader, >=, 0);
    qts = qtest_initf(PI5 " -device pulse-source,pin=GPIO4,period=1000000,"
                      "width=1000 -device pin-recorder,id=rec,pins=GPIO4,"
                      "file=%s", name);

    for (int i = 0; i < 2; i++) {
        /* 2000 pulses are some 60000 bytes, more than stdio keeps */
        qtest_clock_step(qts, SECOND + i * 2 * SECOND);
        rsp = qtest_qmp(qts, "{ 'execute': 'qom-get', 'arguments': {"
            "'path': '/machine/peripheral/rec', 'property': 'failed' }}");
        g_assert_true(qdict_haskey(rsp, "return"));
        g_assert_cmpint(qdict_get_bool(rsp, "return"), ==, i == 1);
        qobject_unref(rsp);
        if (i == 0) {
            close(reader);
        }
    }

    reader = open(name, O_RDONLY | O_NONBLOCK);
    g_assert_cmpint(reader, >=, 0);
    qtest_clock_step(qts, 2 * SECOND);
    g_assert_cmpint(read(reader, buf, sizeof(buf)), <=, 0);
    qtest_quit(qts);
    g_assert_cmpint(read(reader, buf, sizeof(buf)), <=, 0);
    close(reader);
    unlink(name);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/pin-tools/wire", test_wire);
    qtest_add_func("/pin-tools/failed", test_failed);
    qtest_add_func("/pin-tools/sync-out", test_sync_out);
    qtest_add_func("/pin-tools/frequency", test_frequency);
    qtest_add_func("/pin-tools/control", test_control);
    qtest_add_func("/pin-tools/off", test_off);
    qtest_add_func("/pin-tools/jitter", test_jitter);
    qtest_add_func("/pin-tools/wander", test_wander);
    return g_test_run();
}
