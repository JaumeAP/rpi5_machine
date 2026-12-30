/*
 * QTest for the RP1's programmable I/O, by way of its firmware
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The tests ask the firmware as Linux's rp1-pio.c does. The programs are
 * assembled here from the encodings of the RP2040 datasheet, section 3.4,
 * and what they do and when follows from its description of each
 * instruction: one cycle each, of 5 ns at 200 MHz, and their delays.
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "libqtest.h"
#include "move-machine.h"
#include "qobject/qdict.h"

#define MACHINE         "-machine raspi5b,pcie2-preinit=on -m 1G "

#define MILLISECOND     1000000LL
#define CYCLE           5

#define RP1_PERIPH      0x1f00000000ULL
#define SYSCFG          (RP1_PERIPH + 0x008000)
#define PROC_EVENTS     0x08
#define HOST_EVENTS     0x0c
#define HOST_IRQ_EN     0x10
#define HOST_IRQ        0x14
#define SET             0x2000
#define CLR             0x3000
#define INTSTATH        (RP1_PERIPH + 0x10810c)
#define INT_PIO_0       BIT(50 - 32)
#define INT_SYSCFG      BIT(58 - 32)
#define PIO_FIFOS       (RP1_PERIPH + 0x178000)
#define SHMEM           (RP1_PERIPH + 0x400000 + 0xff00)

/* Requests, in the order of Linux's rp1-fw-pio.h */
enum {
    CAN_ADD_PROGRAM, ADD_PROGRAM, REMOVE_PROGRAM, CLEAR_INSTR_MEM,
    SM_CLAIM, SM_UNCLAIM, SM_IS_CLAIMED, SM_INIT, SM_SET_CONFIG, SM_EXEC,
    SM_CLEAR_FIFOS, SM_SET_CLKDIV, SM_SET_PINS, SM_SET_PINDIRS,
    SM_SET_ENABLED, SM_RESTART, SM_CLKDIV_RESTART, SM_ENABLE_SYNC, SM_PUT,
    SM_GET, SM_SET_DMACTRL, GPIO_INIT, GPIO_SET_FUNCTION, GPIO_SET_PULLS,
    GPIO_SET_OUTOVER, GPIO_SET_INOVER, GPIO_SET_OEOVER,
    GPIO_SET_INPUT_ENABLED, GPIO_SET_DRIVE_STRENGTH, READ_HW, WRITE_HW,
    SM_FIFO_STATE, SM_DRAIN_TX, SM_GET_FLAGS, SM_GET_DMACTRL,
    SET_IRQN_SOURCE_MASK_ENABLED, INTERRUPT_GET, INTERRUPT_CLEAR,
    NUM_OPS,
};
#define ANY             0xffff
#define FUNC_PIO        7
#define FLAG_TXSTALL    1
#define FLAG_RXSTALL    2
#define FLAG_TXOVER     4

/* The instructions */
#define DELAY(n)        ((n) << 8)
#define SIDE(v)         ((v) << 12)     /* of one pin, without an enable */
#define JMP(addr)       (addr)
#define JMP_X_DEC(addr) (2 << 5 | (addr))
#define JMP_Y_DEC(addr) (4 << 5 | (addr))
#define JMP_IF(c, addr) ((c) << 5 | (addr))
#define JMP_PIN(addr)   (6 << 5 | (addr))
#define WAIT_GPIO(v, n) (0x2000 | (v) << 7 | (n))
#define WAIT_PIN(v, n)  (0x2000 | (v) << 7 | 1 << 5 | (n))
#define WAIT_IRQ(v, n)  (0x2000 | (v) << 7 | 2 << 5 | (n))
#define IN(from, n)     (0x4000 | (from) << 5 | ((n) & 31))
#define OUT(to, n)      (0x6000 | (to) << 5 | ((n) & 31))
#define PUSH            0x8020
#define PUSH_NOBLOCK    0x8000
#define PULL            0x80a0
#define PULL_NOBLOCK    0x8080
#define MOV(to, from)   (0xa000 | (to) << 5 | (from))
#define NOT             (1 << 3)
#define REVERSE         (2 << 3)
#define NOP             MOV(2, 2)
#define IRQ_SET(n)      (0xc000 | (n))
#define IRQ_WAIT(n)     (0xc020 | (n))
#define IRQ_CLEAR(n)    (0xc040 | (n))
#define SET_(to, v)     (0xe000 | (to) << 5 | (v))
#define PINS            0
#define X               1
#define Y               2
#define TO_NULL         3
#define PINDIRS         4
#define STATUS          5
#define ISR             6
#define OSR             7

/* A state machine's configuration: its four registers */
typedef struct Config {
    uint32_t clkdiv;
    uint32_t execctrl;
    uint32_t shiftctrl;
    uint32_t pinctrl;
} Config;
#define DIV(whole, frac)        ((whole) << 16 | (frac) << 8)
#define WRAP(first, last)       ((last) << 12 | (first) << 7)
#define JMP_ON(pin)             ((pin) << 24)
#define SIDE_DIRS               BIT(29)
#define SIDE_OPTIONAL           BIT(30)
#define IN_RIGHT                BIT(18)
#define OUT_RIGHT               BIT(19)
#define AUTOPUSH(n)             (BIT(16) | ((n) & 31) << 20)
#define AUTOPULL(n)             (BIT(17) | ((n) & 31) << 25)
#define JOIN_TX                 BIT(30)
#define JOIN_RX                 BIT_ULL(31)
#define OUT_PINS(base, n)       ((base) | (n) << 20)
#define SET_PINS(base, n)       ((base) << 5 | (n) << 26)
#define SIDE_PINS(base, n)      ((base) << 10 | (uint32_t)(n) << 29)
#define IN_PINS(base)           ((base) << 15)

typedef struct Edge {
    int64_t when;
    unsigned pin;
    int level;
} Edge;

typedef struct PIOTest {
    QTestState *qts;
    char *record;
    uint32_t base;              /* what the PIO's requests count from */
} PIOTest;

/* Send a request and take its answer; the length of that, or -errno */
static int request(PIOTest *t, uint32_t op, const void *data, uint32_t len,
                   void *reply, uint32_t size)
{
    int32_t head;

    qtest_memwrite(t->qts, SHMEM + 4, data, len);
    qtest_writel(t->qts, SHMEM, op << 16 | len);
    qtest_writel(t->qts, SYSCFG + SET + PROC_EVENTS, 1);
    for (int i = 0; !(qtest_readl(t->qts, SYSCFG + HOST_EVENTS) & 1); i++) {
        g_assert_cmpint(i, <, 1000);
        qtest_clock_step(t->qts, 1000);
    }
    g_assert_cmphex(qtest_readl(t->qts, SYSCFG + PROC_EVENTS) & 1, ==, 0);
    qtest_writel(t->qts, SYSCFG + CLR + HOST_EVENTS, 1);
    g_assert_cmphex(qtest_readl(t->qts, SYSCFG + HOST_EVENTS) & 1, ==, 0);

    head = qtest_readl(t->qts, SHMEM);
    if (head > 0) {
        g_assert_cmpint(head, <=, size);
        qtest_memread(t->qts, SHMEM + 4, reply, head);
    }
    return head;
}

/* One for the PIO that answers with a status, positive or -errno */
static int pio_status(PIOTest *t, uint32_t op, const void *data, uint32_t len)
{
    uint32_t reply[8];
    int ret = request(t, t->base + op, data, len, reply, sizeof(reply));

    if (ret < 0) {
        return ret;
    }
    g_assert_cmpint(ret, ==, 4);
    return reply[0];
}

/* And with up to 4 bytes of data after a status of 0 */
static uint32_t pio_data(PIOTest *t, uint32_t op, const void *data,
                         uint32_t len)
{
    uint32_t reply[2] = {};
    int ret = request(t, t->base + op, data, len, reply, sizeof(reply));

    g_assert_cmpint(ret, >, 4);
    g_assert_cmpuint(reply[0], ==, 0);
    return reply[1];
}

#define pio16(t, op, ...) ({                                            \
    uint16_t _args[] = { __VA_ARGS__ };                                 \
    pio_status(t, op, _args, sizeof(_args));                            \
})

static void pio_test_init(PIOTest *t, const char *args)
{
    uint32_t feature = 'P' << 24 | 'I' << 16 | 'O' << 8 | ' ';
    uint32_t reply[2];
    int fd = g_file_open_tmp("rp1-pio-XXXXXX", &t->record, NULL);

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    t->qts = qtest_initf(MACHINE "-device pin-recorder,file=%s %s", t->record,
                         args);
    qtest_clock_step(t->qts, MILLISECOND);
    g_assert_cmpint(request(t, 2, &feature, 4, reply, sizeof(reply)), ==, 8);
    g_assert_cmpuint(reply[0], !=, 0);
    g_assert_cmpuint(reply[1], ==, NUM_OPS);
    t->base = reply[0];
}

/* End the machine; the edges of its pins after the start */
static GArray *pio_test_quit(PIOTest *t)
{
    GArray *edges = g_array_new(false, false, sizeof(Edge));
    g_autofree char *text = NULL;
    g_auto(GStrv) lines = NULL;

    qtest_quit(t->qts);
    g_assert_true(g_file_get_contents(t->record, &text, NULL, NULL));
    unlink(t->record);
    g_free(t->record);
    lines = g_strsplit(text, "\n", 0);
    for (int i = 0; lines[i] && *lines[i]; i++) {
        Edge edge;

        g_assert_cmpint(sscanf(lines[i], "%" SCNd64 " GPIO%u %d", &edge.when,
                               &edge.pin, &edge.level), ==, 3);
        if (edge.when) {
            g_array_append_val(edges, edge);
        }
    }
    return edges;
}

/* The times of the edges of @pin to @level */
static GArray *times_of(GArray *edges, unsigned pin, int level)
{
    GArray *times = g_array_new(false, false, sizeof(int64_t));

    for (int i = 0; i < edges->len; i++) {
        Edge *edge = &g_array_index(edges, Edge, i);

        if (edge->pin == pin && edge->level == level) {
            g_array_append_val(times, edge->when);
        }
    }
    return times;
}

#define TIME(times, i)  g_array_index(times, int64_t, i)

static int add_program(PIOTest *t, const uint16_t *instrs, unsigned num)
{
    uint16_t args[34] = { num, ANY };

    memcpy(args + 2, instrs, 2 * num);
    return pio_status(t, ADD_PROGRAM, args, sizeof(args));
}

/* Load a program, claim a state machine and make it ready to run it */
static int setup(PIOTest *t, const uint16_t *instrs, unsigned num, Config c)
{
    int offset = add_program(t, instrs, num);
    int sm = pio16(t, SM_CLAIM, 0);
    struct {
        uint16_t sm;
        uint16_t pc;
        Config c;
    } args = { sm, offset, c };

    g_assert_cmpint(offset, >=, 0);
    g_assert_cmpint(sm, >=, 0);
    if (!c.execctrl) {
        args.c.execctrl = WRAP(offset, offset + num - 1);
    }
    g_assert_cmpint(pio_status(t, SM_INIT, &args, sizeof(args)), ==, 0);
    return sm;
}

/* Give pins to the PIO, as outputs that are low, or as inputs */
static void setup_pins(PIOTest *t, int sm, unsigned base, unsigned num,
                       bool out)
{
    struct {
        uint16_t sm;
        uint16_t reserved;
        uint32_t values;
        uint32_t mask;
    } args = { sm, 0, 0, MAKE_64BIT_MASK(base, num) };

    g_assert_cmpint(pio_status(t, SM_SET_PINS, &args, sizeof(args)), ==, 0);
    args.values = out ? args.mask : 0;
    g_assert_cmpint(pio_status(t, SM_SET_PINDIRS, &args, sizeof(args)), ==, 0);
    for (int i = 0; i < num; i++) {
        g_assert_cmpint(pio16(t, GPIO_SET_FUNCTION, base + i, FUNC_PIO), ==, 0);
    }
}

static void enable(PIOTest *t, int sm, bool enabled)
{
    g_assert_cmpint(pio16(t, SM_SET_ENABLED, BIT(sm), enabled), ==, 0);
}

static int put(PIOTest *t, int sm, uint32_t data, bool blocking)
{
    uint32_t args[] = { sm | blocking << 16, data };

    return pio_status(t, SM_PUT, args, sizeof(args));
}

static uint32_t get(PIOTest *t, int sm)
{
    uint32_t args[] = { sm | 1 << 16, 0 };

    return pio_data(t, SM_GET, args, sizeof(args));
}

/* The level of a FIFO, | 1 << 16 if it is empty and 1 << 24 if full */
static uint32_t fifo_state(PIOTest *t, int sm, bool tx)
{
    uint16_t args[] = { sm, tx, 0, 0 };

    return pio_data(t, SM_FIFO_STATE, args, sizeof(args));
}

static uint32_t fifo_flags(PIOTest *t, int sm, uint32_t flags, bool clear,
                           uint32_t timeout_us)
{
    uint32_t args[] = { sm | clear << 16, flags, timeout_us };

    return pio_data(t, SM_GET_FLAGS, args, sizeof(args));
}

static void test_mailbox(void)
{
    PIOTest t;
    uint32_t reply[8];
    uint32_t other = 'T' << 24 | 'E' << 16 | 'S' << 8 | 'T';
    uint32_t version[] = { 0 };

    pio_test_init(&t, "");
    /* A version is of 160 bits */
    g_assert_cmpint(request(&t, 1, NULL, 0, reply, sizeof(reply)), ==, 20);
    /* A feature there is not has no requests */
    g_assert_cmpint(request(&t, 2, &other, 4, reply, sizeof(reply)), ==, 8);
    g_assert_cmpuint(reply[0], ==, 0);
    /* A request there is not is an error */
    g_assert_cmpint(request(&t, t.base + NUM_OPS, version, 4, reply,
                            sizeof(reply)), <, 0);

    /* The doorbell is an interrupt if enabled, until it is cleared */
    qtest_writel(t.qts, SYSCFG + SET + HOST_IRQ_EN, 1);
    qtest_writel(t.qts, SHMEM, 1 << 16);
    qtest_writel(t.qts, SYSCFG + SET + PROC_EVENTS, 1);
    g_assert_cmphex(qtest_readl(t.qts, INTSTATH) & INT_SYSCFG, ==, 0);
    qtest_clock_step(t.qts, MILLISECOND);
    g_assert_cmphex(qtest_readl(t.qts, SYSCFG + HOST_IRQ), ==, 1);
    g_assert_cmphex(qtest_readl(t.qts, INTSTATH) & INT_SYSCFG, ==, INT_SYSCFG);
    qtest_writel(t.qts, SYSCFG + CLR + HOST_EVENTS, 1);
    g_assert_cmphex(qtest_readl(t.qts, INTSTATH) & INT_SYSCFG, ==, 0);
    g_array_unref(pio_test_quit(&t));
}

/* The instruction memory and the state machines are given out */
static void test_resources(void)
{
    static const uint16_t bad_lengths[] = { 0, 33, 64, 65, 0xffff };
    uint16_t program[34] = { 20, ANY };
    PIOTest t;

    pio_test_init(&t, "");
    g_assert_cmpint(pio_status(&t, CAN_ADD_PROGRAM, program, 4), >, 0);
    /* From the top down, as the SDK */
    g_assert_cmpint(pio_status(&t, ADD_PROGRAM, program, sizeof(program)), ==,
                    12);
    g_assert_cmpint(pio_status(&t, CAN_ADD_PROGRAM, program, 4), <=, 0);
    g_assert_cmpint(pio_status(&t, ADD_PROGRAM, program, sizeof(program)), <,
                    0);
    program[0] = 3;
    program[1] = 5;
    g_assert_cmpint(pio_status(&t, ADD_PROGRAM, program, sizeof(program)), ==,
                    5);
    program[0] = 20;
    program[1] = 12;
    /* No room for any of these lengths, which a build with -fsanitize checks */
    for (int i = 0; i < ARRAY_SIZE(bad_lengths); i++) {
        uint16_t bad[2] = { bad_lengths[i], ANY };

        g_assert_cmpint(pio_status(&t, CAN_ADD_PROGRAM, bad, 4), <=, 0);
        g_assert_cmpint(pio_status(&t, ADD_PROGRAM, bad, 4), <, 0);
        g_assert_cmpint(pio_status(&t, REMOVE_PROGRAM, bad, 4), <, 0);
    }
    g_assert_cmpint(pio_status(&t, REMOVE_PROGRAM, program, 4), ==, 0);
    program[1] = ANY;
    g_assert_cmpint(pio_status(&t, ADD_PROGRAM, program, sizeof(program)), ==,
                    12);

    g_assert_cmpint(pio16(&t, SM_CLAIM, BIT(1)), ==, 0);
    g_assert_cmpint(pio16(&t, SM_CLAIM, BIT(1)), <, 0);
    g_assert_cmpint(pio16(&t, SM_IS_CLAIMED, BIT(1)), ==, 1);
    g_assert_cmpint(pio16(&t, SM_CLAIM, 0), ==, 0);
    g_assert_cmpint(pio16(&t, SM_CLAIM, 0), ==, 2);
    g_assert_cmpint(pio16(&t, SM_CLAIM, 0), ==, 3);
    g_assert_cmpint(pio16(&t, SM_CLAIM, 0), <, 0);
    g_assert_cmpint(pio16(&t, SM_UNCLAIM, BIT(2)), ==, 0);
    g_assert_cmpint(pio16(&t, SM_CLAIM, 0), ==, 2);
    g_array_unref(pio_test_quit(&t));
}

/*
 * A square wave of four cycles, two of them high: with a divider of 1, of
 * 2.5, which makes ten of them, and of 3 with a clock 100 ppm fast.
 */
static void test_square(void)
{
    static const uint16_t program[] = {
        SET_(PINS, 1) | DELAY(1), SET_(PINS, 0), JMP(0),
    };
    static const struct {
        const char *args;
        uint32_t div;
        int64_t period;
    } cases[] = {
        { "", DIV(1, 0), 4 * CYCLE },
        { "", DIV(2, 128), 10 * CYCLE },
        { "-global rp1-pio.clock-error-ppt=100000000", DIV(3, 0), 12 * CYCLE },
    };

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {
        g_autoptr(GArray) edges = NULL;
        g_autoptr(GArray) up = NULL;
        g_autoptr(GArray) down = NULL;
        PIOTest t;
        int sm, last;

        pio_test_init(&t, cases[i].args);
        sm = setup(&t, program, ARRAY_SIZE(program), (Config) {
            .clkdiv = cases[i].div,
            .pinctrl = SET_PINS(12, 1),
        });
        setup_pins(&t, sm, 12, 1, true);
        enable(&t, sm, true);
        qtest_clock_step(t.qts, MILLISECOND);
        edges = pio_test_quit(&t);
        up = times_of(edges, 12, 1);
        down = times_of(edges, 12, 0);

        last = up->len - 1;
        g_assert_cmpint(last, >, MILLISECOND / cases[i].period - 100);
        if (*cases[i].args) {
            /* A part in 10^4 of the time, to the nanosecond */
            int64_t nominal = last * cases[i].period;

            g_assert_cmpint(TIME(up, last) - TIME(up, 0), >=,
                            nominal - nominal / 10000 - 1);
            g_assert_cmpint(TIME(up, last) - TIME(up, 0), <=,
                            nominal - nominal / 10000 + 1);
            continue;
        }
        for (int n = 0; n < last; n++) {
            g_assert_cmpint(TIME(up, n + 1) - TIME(up, n), ==,
                            cases[i].period);
            g_assert_cmpint(TIME(down, n) - TIME(up, n), ==,
                            cases[i].period / 2);
        }
    }
}

/*
 * A pulse as long as the FIFO says: SET takes a cycle and JMP X-- as many as
 * X and one. A second value waits for the first pulse to end, and with it
 * low for the cycles of SET, PULL and MOV.
 */
static void test_delay(void)
{
    static const uint16_t program[] = {
        PULL, MOV(X, OSR), SET_(PINS, 1), JMP_X_DEC(3), SET_(PINS, 0),
    };
    g_autoptr(GArray) edges = NULL;
    g_autoptr(GArray) up = NULL;
    g_autoptr(GArray) down = NULL;
    PIOTest t;
    int sm;

    pio_test_init(&t, "");
    sm = setup(&t, program, ARRAY_SIZE(program), (Config) {
        .clkdiv = DIV(1, 0),
        .pinctrl = SET_PINS(27, 1),
    });
    setup_pins(&t, sm, 27, 1, true);
    enable(&t, sm, true);
    g_assert_cmpint(put(&t, sm, 1000000, true), ==, 0);
    g_assert_cmpint(put(&t, sm, 3, true), ==, 0);
    qtest_clock_step(t.qts, 10 * MILLISECOND);

    edges = pio_test_quit(&t);
    up = times_of(edges, 27, 1);
    down = times_of(edges, 27, 0);
    g_assert_cmpint(up->len, ==, 2);
    g_assert_cmpint(down->len, ==, 2);
    g_assert_cmpint(TIME(down, 0) - TIME(up, 0), ==, 1000002 * CYCLE);
    g_assert_cmpint(TIME(up, 1) - TIME(down, 0), ==, 3 * CYCLE);
    g_assert_cmpint(TIME(down, 1) - TIME(up, 1), ==, 5 * CYCLE);
}

/*
 * A pin that follows another: an edge passes the two flip-flops of the
 * synchroniser, WAIT sees it, and SET is in the next cycle. The input goes
 * up 2 ns after a cycle has begun.
 */
static void test_follow(void)
{
    static const uint16_t program[] = {
        WAIT_PIN(1, 0), SET_(PINS, 1), WAIT_PIN(0, 0), SET_(PINS, 0),
    };
    g_autoptr(GArray) edges = NULL;
    g_autoptr(GArray) up = NULL;
    g_autoptr(GArray) down = NULL;
    PIOTest t;
    int sm;

    pio_test_init(&t, "-device pulse-source,pin=GPIO17,period=10000,"
                      "width=2003,offset=5000002");
    sm = setup(&t, program, ARRAY_SIZE(program), (Config) {
        .clkdiv = DIV(1, 0),
        .pinctrl = SET_PINS(18, 1) | IN_PINS(17),
    });
    setup_pins(&t, sm, 17, 1, false);
    setup_pins(&t, sm, 18, 1, true);
    enable(&t, sm, true);
    qtest_clock_step(t.qts, 10 * MILLISECOND);

    edges = pio_test_quit(&t);
    up = times_of(edges, 18, 1);
    down = times_of(edges, 18, 0);
    g_assert_cmpint(up->len, >=, 500);
    for (int i = 0; i < 500; i++) {
        g_assert_cmpint(TIME(up, i), ==,
                        5 * MILLISECOND + i * 10000 + 3 * CYCLE);
        g_assert_cmpint(TIME(down, i), ==,
                        5 * MILLISECOND + 2005 + i * 10000 + 3 * CYCLE);
    }
}

/*
 * Data with a clock beside it, the SDK's clocked output: a bit is out as the
 * clock falls, and the clock rises a cycle later. With autopull there is no
 * gap between two words of 8 bits, most significant first.
 */
static void test_shift_out(void)
{
    static const uint16_t program[] = {
        OUT(PINS, 1), NOP | SIDE(1),
    };
    g_autoptr(GArray) edges = NULL;
    g_autoptr(GArray) clock = NULL;
    uint32_t bits = 0;
    int level = 0, next = 0;
    PIOTest t;
    int sm;

    pio_test_init(&t, "");
    sm = setup(&t, program, ARRAY_SIZE(program), (Config) {
        .clkdiv = DIV(1, 0),
        .shiftctrl = AUTOPULL(8),
        .pinctrl = OUT_PINS(10, 1) | SIDE_PINS(11, 1),
    });
    setup_pins(&t, sm, 10, 2, true);
    g_assert_cmpint(put(&t, sm, 0xa5000000, true), ==, 0);
    g_assert_cmpint(put(&t, sm, 0x3c000000, true), ==, 0);
    g_assert_cmphex(fifo_state(&t, sm, true), ==, 2);
    g_assert_cmphex(fifo_flags(&t, sm, FLAG_TXSTALL, false, 0), ==, 0);
    enable(&t, sm, true);
    qtest_clock_step(t.qts, MILLISECOND);
    g_assert_cmphex(fifo_state(&t, sm, true), ==, 1 << 16);
    g_assert_cmphex(fifo_flags(&t, sm, FLAG_TXSTALL, true, 0), ==,
                    FLAG_TXSTALL);

    edges = pio_test_quit(&t);
    clock = times_of(edges, 11, 1);
    g_assert_cmpint(clock->len, ==, 16);
    for (int i = 0; i < 16; i++) {
        g_assert_cmpint(TIME(clock, i), ==, TIME(clock, 0) + i * 2 * CYCLE);
        for (; next < edges->len &&
               g_array_index(edges, Edge, next).when <= TIME(clock, i);
             next++) {
            if (g_array_index(edges, Edge, next).pin == 10) {
                level = g_array_index(edges, Edge, next).level;
            }
        }
        bits = bits << 1 | level;
    }
    g_assert_cmphex(bits, ==, 0xa53c);
}

/* What the pins are, in the FIFO, until that is full; and twice that */
static void test_input(void)
{
    static const uint16_t program[] = { IN(PINS, 8), PUSH };
    PIOTest t;
    int sm;

    for (int join = 0; join < 2; join++) {
        unsigned depth = join ? 16 : 8;

        pio_test_init(&t, "");
        for (int i = 0; i < 8; i++) {
            qtest_qmp_assert_success(t.qts, "{ 'execute': 'qom-set',"
                "'arguments': { 'path': '/machine/rp1/gpio', 'property': %s,"
                "'value': %s }}",
                (const char *[]) { "gpio20", "gpio21", "gpio22", "gpio23",
                                   "gpio24", "gpio25", "gpio26", "gpio27" }[i],
                0x96 & BIT(i) ? "high" : "low");
        }
        sm = setup(&t, program, 2, (Config) {
            .clkdiv = DIV(1, 0),
            .shiftctrl = (join ? JOIN_RX : 0) | IN_RIGHT,
            .pinctrl = IN_PINS(20),
        });
        setup_pins(&t, sm, 20, 8, false);
        enable(&t, sm, true);
        g_assert_cmphex(fifo_state(&t, sm, false), ==, depth | 1 << 24);
        g_assert_cmphex(fifo_flags(&t, sm, FLAG_RXSTALL, false, 0), ==,
                        FLAG_RXSTALL);
        enable(&t, sm, false);
        for (int i = 0; i < depth; i++) {
            /* Shifted in from the left; by the window that DMA uses, too */
            g_assert_cmphex(i % 2 ? get(&t, sm)
                                  : qtest_readl(t.qts, PIO_FIFOS + 0x10), ==,
                            0x96000000);
        }
        g_assert_cmphex(fifo_state(&t, sm, false), ==, 1 << 16);
        g_array_unref(pio_test_quit(&t));
    }
}

/* Instructions one by one, in a machine that does not run */
static void test_exec(void)
{
    static const uint16_t halt[] = { JMP(0) };
    static const struct {
        uint16_t instrs[4];
        uint32_t result;
    } cases[] = {
        { { SET_(X, 5), MOV(ISR, X | NOT) }, ~5u },
        { { SET_(X, 5), MOV(ISR, X | REVERSE) }, 0xa0000000 },
        /* Left: the low bits of Y after those of X */
        { { SET_(X, 21), SET_(Y, 10), IN(X, 5), IN(Y, 4) }, 21 << 4 | 10 },
        /* OSR to the left: its high bits first */
        { { SET_(X, 6), MOV(OSR, X | REVERSE), OUT(Y, 4), MOV(ISR, Y) }, 6 },
        /* PULL of an empty FIFO that does not block takes X: 3.4.7.2 */
        { { SET_(X, 19), PULL_NOBLOCK, MOV(ISR, OSR) }, 19 },
        /* The TX FIFO has fewer entries than the 1 of STATUS_N */
        { { MOV(ISR, STATUS) }, UINT32_MAX },
    };
    uint32_t args[] = { 0xf0000000 + 0xd8 /* SM0_ADDR */, 4 };
    PIOTest t;
    int sm;

    pio_test_init(&t, "");
    sm = setup(&t, halt, 1, (Config) {
        .clkdiv = DIV(1, 0),
        .execctrl = WRAP(0, 31) | 1,
    });
    g_assert_cmpint(sm, ==, 0);
    /* A program of one instruction is at the top, and pc at it */
    g_assert_cmpuint(pio_data(&t, READ_HW, args, sizeof(args)), ==, 31);

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {
        g_assert_cmpint(pio16(&t, SM_RESTART, BIT(sm)), ==, 0);
        for (int n = 0; n < 4 && cases[i].instrs[n]; n++) {
            g_assert_cmpint(pio16(&t, SM_EXEC, sm, cases[i].instrs[n], 0), ==,
                            0);
        }
        g_assert_cmpint(pio16(&t, SM_EXEC, sm, PUSH, 2), ==, 0);
        g_assert_cmphex(get(&t, sm), ==, cases[i].result);
    }
    /* That is no stall. FDEBUG, section 3.7: only of a PULL that blocks */
    g_assert_cmphex(fifo_flags(&t, sm, FLAG_TXSTALL, false, 0), ==, 0);

    /* One that blocks says so until it can end */
    g_assert_cmpint(pio16(&t, SM_EXEC, sm, PULL, 2), ==, -11);
    g_assert_cmpint(pio16(&t, SM_EXEC, sm, PULL, 3), ==, -11);
    g_assert_cmphex(fifo_flags(&t, sm, FLAG_TXSTALL, true, 0), ==,
                    FLAG_TXSTALL);
    g_assert_cmpint(put(&t, sm, 1234, true), ==, 0);
    g_assert_cmpint(pio16(&t, SM_EXEC, sm, PULL, 3), ==, 0);

    /* Eight fit, a blocking put waits, and one that does not is lost */
    for (int i = 0; i < 8; i++) {
        g_assert_cmpint(put(&t, sm, i, true), ==, 0);
    }
    g_assert_cmpint(put(&t, sm, 8, true), ==, -11);
    g_assert_cmphex(fifo_flags(&t, sm, FLAG_TXOVER, false, 0), ==, 0);
    g_assert_cmpint(put(&t, sm, 8, false), ==, 0);
    g_assert_cmphex(fifo_flags(&t, sm, FLAG_TXOVER, false, 0), ==,
                    FLAG_TXOVER);
    g_assert_cmpint(pio16(&t, SM_DRAIN_TX, sm), ==, 0);
    g_assert_cmphex(fifo_state(&t, sm, true), ==, 1 << 16);

    /* PUSH: a ninth is lost without BLOCK, and waits for room with it */
    for (int i = 0; i < 9; i++) {
        g_assert_cmpint(pio16(&t, SM_EXEC, sm, SET_(X, i), 0), ==, 0);
        g_assert_cmpint(pio16(&t, SM_EXEC, sm, MOV(ISR, X), 0), ==, 0);
        g_assert_cmpint(pio16(&t, SM_EXEC, sm, PUSH_NOBLOCK, 2), ==, 0);
    }
    g_assert_cmpint(pio16(&t, SM_EXEC, sm, SET_(X, 9), 0), ==, 0);
    g_assert_cmpint(pio16(&t, SM_EXEC, sm, MOV(ISR, X), 0), ==, 0);
    g_assert_cmpint(pio16(&t, SM_EXEC, sm, PUSH, 2), ==, -11);
    for (int i = 0; i < 8; i++) {
        g_assert_cmpuint(get(&t, sm), ==, i);
    }
    g_assert_cmpuint(get(&t, sm), ==, 9);
    g_assert_cmphex(fifo_state(&t, sm, false), ==, 1 << 16);

    /* WAIT 1 IRQ takes the flag it has waited for */
    g_assert_cmpint(pio16(&t, SM_EXEC, sm, IRQ_SET(5), 2), ==, 0);
    g_assert_cmpint(pio16(&t, SM_EXEC, sm, WAIT_IRQ(1, 5), 2), ==, 0);
    g_assert_cmpint(pio16(&t, SM_EXEC, sm, WAIT_IRQ(1, 5), 2), ==, -11);
    g_array_unref(pio_test_quit(&t));
}

/* Six pins from 27 on: that, four without a place on the header, and 0 */
static void test_round(void)
{
    static const uint16_t program[] = { PULL, OUT(PINS, 6), JMP(2) };
    g_autoptr(GArray) edges = NULL;
    g_autoptr(GArray) up = NULL;
    g_autoptr(GArray) last = NULL;
    PIOTest t;
    int sm;

    pio_test_init(&t, "");
    sm = setup(&t, program, ARRAY_SIZE(program), (Config) {
        .clkdiv = DIV(1, 0),
        .shiftctrl = OUT_RIGHT,
        .pinctrl = OUT_PINS(27, 6),
    });
    setup_pins(&t, sm, 27, 1, true);
    setup_pins(&t, sm, 0, 1, true);
    enable(&t, sm, true);
    g_assert_cmpint(put(&t, sm, BIT(5), true), ==, 0);
    qtest_clock_step(t.qts, MILLISECOND);

    edges = pio_test_quit(&t);
    up = times_of(edges, 0, 1);
    last = times_of(edges, 27, 1);
    g_assert_cmpint(up->len, ==, 1);
    g_assert_cmpint(last->len, ==, 0);
}

/*
 * A state machine in the middle of a wait of 5 ms goes on in another QEMU,
 * with what is in its registers and FIFOs. A recorder cannot move.
 */
static void test_moving(void)
{
    static const uint16_t program[] = {
        PULL, MOV(X, OSR), JMP_X_DEC(2), PULL, MOV(ISR, OSR), PUSH,
    };
    PIOTest t = { .qts = qtest_init(MACHINE), .record = NULL };
    uint32_t feature = 'P' << 24 | 'I' << 16 | 'O' << 8 | ' ';
    uint32_t reply[2];
    QTestState *dst;
    int64_t now;
    int sm;

    qtest_clock_step(t.qts, MILLISECOND);
    g_assert_cmpint(request(&t, 2, &feature, 4, reply, sizeof(reply)), ==, 8);
    t.base = reply[0];
    sm = setup(&t, program, ARRAY_SIZE(program), (Config) {
        .clkdiv = DIV(1, 0),
    });
    g_assert_cmpint(put(&t, sm, 1000000, true), ==, 0);
    g_assert_cmpint(put(&t, sm, 0x12345678, true), ==, 0);
    enable(&t, sm, true);
    now = qtest_clock_step(t.qts, 2 * MILLISECOND);

    dst = qtest_init(MACHINE "-incoming defer");
    move_machine(t.qts, dst, now);
    qtest_quit(t.qts);
    t.qts = dst;

    g_assert_cmpint(pio16(&t, SM_IS_CLAIMED, BIT(sm)), ==, 1);
    qtest_clock_step(t.qts, 2900000);
    g_assert_cmphex(fifo_state(&t, sm, false), ==, 1 << 16);
    qtest_clock_step(t.qts, 100000);
    g_assert_cmphex(get(&t, sm), ==, 0x12345678);
    qtest_quit(t.qts);
}

/* A program that interrupts the host and waits for it */
static void test_irq(void)
{
    static const uint16_t program[] = {
        SET_(PINS, 1), IRQ_WAIT(0), SET_(PINS, 0), JMP(3),
    };
    uint32_t source[] = { 0 | 1 << 16, BIT(8) };
    g_autoptr(GArray) edges = NULL;
    PIOTest t;
    int sm;

    pio_test_init(&t, "");
    sm = setup(&t, program, ARRAY_SIZE(program), (Config) {
        .clkdiv = DIV(1, 0),
        .pinctrl = SET_PINS(13, 1),
    });
    setup_pins(&t, sm, 13, 1, true);
    g_assert_cmpint(pio_status(&t, SET_IRQN_SOURCE_MASK_ENABLED, source,
                               sizeof(source)), ==, 0);
    g_assert_cmphex(qtest_readl(t.qts, INTSTATH) & INT_PIO_0, ==, 0);
    enable(&t, sm, true);
    qtest_clock_step(t.qts, MILLISECOND);
    g_assert_cmphex(qtest_readl(t.qts, INTSTATH) & INT_PIO_0, ==, INT_PIO_0);
    g_assert_cmpuint(pio_data(&t, INTERRUPT_GET, (uint32_t[]) { 0 }, 4), ==, 1);

    g_assert_cmpint(pio16(&t, INTERRUPT_CLEAR, 0), ==, 0);
    g_assert_cmphex(qtest_readl(t.qts, INTSTATH) & INT_PIO_0, ==, 0);
    qtest_clock_step(t.qts, MILLISECOND);
    edges = pio_test_quit(&t);
    g_assert_cmpint(edges->len, ==, 2);
    g_assert_cmpint(g_array_index(edges, Edge, 1).when -
                    g_array_index(edges, Edge, 0).when, >, MILLISECOND);
}

/* Two started together run together, and one can wait for the other */
static void test_two(void)
{
    static const uint16_t first[] = {
        SET_(PINS, 1) | DELAY(9), IRQ_SET(4) /* no host sees it */,
        SET_(PINS, 0) | DELAY(20),
    };
    static const uint16_t second[] = {
        SET_(PINS, 1), WAIT_IRQ(1, 4), SET_(PINS, 0) | DELAY(20),
        NOP | DELAY(8),
    };
    g_autoptr(GArray) edges = NULL;
    GArray *up[2], *down[2];
    PIOTest t;
    int a, b;

    pio_test_init(&t, "");
    a = setup(&t, first, ARRAY_SIZE(first), (Config) {
        .clkdiv = DIV(1, 0), .pinctrl = SET_PINS(22, 1),
    });
    b = setup(&t, second, ARRAY_SIZE(second), (Config) {
        .clkdiv = DIV(1, 0), .pinctrl = SET_PINS(23, 1),
    });
    setup_pins(&t, a, 22, 2, true);
    g_assert_cmpint(pio16(&t, SM_ENABLE_SYNC, BIT(a) | BIT(b)), ==, 0);
    qtest_clock_step(t.qts, 10000);

    edges = pio_test_quit(&t);
    for (int i = 0; i < 2; i++) {
        up[i] = times_of(edges, 22 + i, 1);
        down[i] = times_of(edges, 22 + i, 0);
    }
    g_assert_cmpint(up[0]->len, >, 1);
    g_assert_cmpint(up[1]->len, >, 1);
    g_assert_cmpint(TIME(up[0], 0), ==, TIME(up[1], 0));
    /* Ten cycles of SET and one of IRQ */
    g_assert_cmpint(TIME(down[0], 0) - TIME(up[0], 0), ==, 11 * CYCLE);
    /* WAIT sees the flag in the cycle after IRQ's, and SET is the next */
    g_assert_cmpint(TIME(down[1], 0) - TIME(up[1], 0), ==, 12 * CYCLE);
    for (int i = 0; i < 2; i++) {
        g_array_unref(up[i]);
        g_array_unref(down[i]);
    }
}

/*
 * "Side-set [...] always takes place on the first cycle of the attached
 * instruction" (3.2.4), also of a JMP to itself: that of a count, and one
 * without end. With a divider of 20 a cycle is of 100 ns.
 */
static void test_side_loop(void)
{
    static const uint16_t program[] = {
        NOP | SIDE(1), SET_(X, 20) | SIDE(0), JMP_X_DEC(2) | SIDE(1),
        JMP(3) | SIDE(0),
    };
    static const int64_t cycles[] = { 0, 1, 2, 2 + 21 };
    g_autoptr(GArray) edges = NULL;
    PIOTest t;
    int sm;

    pio_test_init(&t, "");
    sm = setup(&t, program, ARRAY_SIZE(program), (Config) {
        .clkdiv = DIV(20, 0),
        .pinctrl = SIDE_PINS(12, 1),
    });
    setup_pins(&t, sm, 12, 1, true);
    enable(&t, sm, true);
    qtest_clock_step(t.qts, MILLISECOND);

    edges = pio_test_quit(&t);
    g_assert_cmpint(edges->len, ==, ARRAY_SIZE(cycles));
    for (int i = 0; i < edges->len; i++) {
        Edge *edge = &g_array_index(edges, Edge, i);

        g_assert_cmpint(edge->level, ==, !(i % 2));
        g_assert_cmpint(edge->when - g_array_index(edges, Edge, 0).when, ==,
                        cycles[i] * 20 * CYCLE);
    }
}

/* Run @first and @second, of one instruction, together; the edges of pin 12 */
static GArray *run_together(uint16_t first, uint16_t second, uint32_t pins)
{
    PIOTest t;
    int a, b;

    pio_test_init(&t, "");
    a = setup(&t, &first, 1, (Config) {
        .clkdiv = DIV(1, 0), .pinctrl = pins,
    });
    b = setup(&t, &second, 1, (Config) {
        .clkdiv = DIV(1, 0), .pinctrl = pins,
    });
    g_assert_cmpint(a, <, b);
    setup_pins(&t, a, 12, 1, true);
    g_assert_cmpint(pio16(&t, SM_ENABLE_SYNC, BIT(a) | BIT(b)), ==, 0);
    qtest_clock_step(t.qts, 10000);
    return pio_test_quit(&t);
}

/*
 * Of the writes of a cycle to a pin, that of "the highest-numbered state
 * machine" is applied; and "if the same state machine performs a SET/OUT and
 * a side-set on the same GPIO simultaneously, the side-set is used" (3.2.5,
 * 3.5.6.1). The others are not seen, not even for a moment.
 */
static void test_shared_pin(void)
{
    const uint32_t set = SET_PINS(12, 1);
    const uint32_t both = set | SIDE_PINS(12, 1);
    const struct {
        uint16_t first;
        uint16_t second;
        uint32_t pins;
        int edges;
    } cases[] = {
        { SET_(PINS, 1), SET_(PINS, 0), set, 0 },
        { SET_(PINS, 0), SET_(PINS, 1), set, 1 },
        { SET_(PINS, 1) | SIDE(0), SET_(PINS, 1) | SIDE(0), both, 0 },
        { SET_(PINS, 0) | SIDE(1), SET_(PINS, 0) | SIDE(1), both, 1 },
    };

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {
        g_autoptr(GArray) edges = run_together(cases[i].first, cases[i].second,
                                               cases[i].pins);

        g_test_message("case %d", i);
        g_assert_cmpint(edges->len, ==, cases[i].edges);
    }
}

/*
 * "When a flag is both set and cleared on the same cycle, the set takes
 * precedence and the clear is ignored" (3.2.7)
 */
static void test_shared_flag(void)
{
    static const uint16_t first[] = { IRQ_SET(4), JMP(1) };
    static const uint16_t second[] = {
        IRQ_CLEAR(4), WAIT_IRQ(1, 4), SET_(PINS, 1), JMP(3),
    };
    g_autoptr(GArray) edges = NULL;
    PIOTest t;
    int a, b;

    pio_test_init(&t, "");
    a = setup(&t, first, ARRAY_SIZE(first), (Config) { .clkdiv = DIV(1, 0) });
    b = setup(&t, second, ARRAY_SIZE(second), (Config) {
        .clkdiv = DIV(1, 0), .pinctrl = SET_PINS(12, 1),
    });
    setup_pins(&t, b, 12, 1, true);
    g_assert_cmpint(pio16(&t, SM_ENABLE_SYNC, BIT(a) | BIT(b)), ==, 0);
    qtest_clock_step(t.qts, 10000);
    edges = pio_test_quit(&t);
    g_assert_cmpint(edges->len, ==, 1);
}

/*
 * A state machine that waits for a flag sees the change that another makes in
 * the very cycle in which it begins to wait, in the next one. The first of
 * each pair marks the cycle in which both begin on pin 12.
 */
static void test_flag_race(void)
{
    static const uint16_t set[] = { IRQ_SET(4) | SIDE(1), JMP(1) | SIDE(1) };
    static const uint16_t wait[] = { WAIT_IRQ(1, 4), SET_(PINS, 1), JMP(2) };
    static const uint16_t take[] = {
        WAIT_IRQ(1, 4) | SIDE(1), JMP(1) | SIDE(1),
    };
    static const uint16_t give[] = { IRQ_WAIT(4), SET_(PINS, 1), JMP(2) };
    static const struct {
        const uint16_t *first, *second;
        int cycles;
    } cases[] = {
        { set, wait, 2 },       /* set, seen, and the pin */
        { take, give, 3 },      /* set, seen and cleared, seen, and the pin */
    };

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {
        g_autoptr(GArray) edges = NULL;
        PIOTest t;
        int a, b;

        pio_test_init(&t, "");
        a = setup(&t, cases[i].first, 2, (Config) {
            .clkdiv = DIV(1, 0), .pinctrl = SIDE_PINS(12, 1),
        });
        b = setup(&t, cases[i].second, 3, (Config) {
            .clkdiv = DIV(1, 0), .pinctrl = SET_PINS(13, 1),
        });
        g_assert_cmpint(a, <, b);
        setup_pins(&t, a, 12, 2, true);
        g_assert_cmpint(pio16(&t, SM_ENABLE_SYNC, BIT(a) | BIT(b)), ==, 0);
        qtest_clock_step(t.qts, MILLISECOND);
        edges = pio_test_quit(&t);
        g_assert_cmpint(edges->len, ==, 2);
        g_assert_cmpint(g_array_index(edges, Edge, 1).pin, ==, 13);
        g_assert_cmpint(g_array_index(edges, Edge, 1).when -
                        g_array_index(edges, Edge, 0).when, ==,
                        cases[i].cycles * CYCLE);
    }
}

/* A clock that is e too fast counts n cycles in n * 5 ns / (1 + e) */
static void test_clock_error(void)
{
    static const uint16_t program[] = {
        PULL, MOV(X, OSR), SET_(PINS, 1), JMP_X_DEC(3), SET_(PINS, 0), JMP(5),
    };
    static const struct {
        const char *args;
        int64_t ns;
    } cases[] = {
        /* 0.1 s / 1.001, and / 0.999 */
        { "-global rp1-pio.clock-error-ppt=1000000000", 99900100 },
        { "-global rp1-pio.clock-error-ppt=-1000000000", 100100100 },
    };

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {
        g_autoptr(GArray) edges = NULL;
        PIOTest t;
        int sm;

        pio_test_init(&t, cases[i].args);
        sm = setup(&t, program, ARRAY_SIZE(program), (Config) {
            .clkdiv = DIV(1, 0),
            .pinctrl = SET_PINS(12, 1),
        });
        setup_pins(&t, sm, 12, 1, true);
        enable(&t, sm, true);
        g_assert_cmpint(put(&t, sm, 20000000 - 2, true), ==, 0);
        qtest_clock_step(t.qts, 200 * MILLISECOND);
        edges = pio_test_quit(&t);
        g_assert_cmpint(edges->len, ==, 2);
        g_assert_cmpint(llabs(g_array_index(edges, Edge, 1).when -
                              g_array_index(edges, Edge, 0).when -
                              cases[i].ns), <=, 1);
    }
}

/*
 * Programs made at random, with loops, delays, side-sets, pins that several
 * drive, FIFOs that run dry or over, and flags and pins by which they wait for
 * each other: half of the programs do little else. They must do the same, to the cycle,
 * if the model takes its shortcuts, if it goes through each cycle, and
 * whenever the host looks.
 */
#define FUZZ_PIN        4
#define FUZZ_PINS       6
#define FUZZ_EVENTS     12

typedef struct Fuzz {
    unsigned num_sms;
    unsigned len[4];
    uint16_t instrs[4][8];
    Config config[4];
    struct {
        unsigned wait;          /* before the host looks */
        uint32_t reg;
        unsigned sm;            /* whose FIFOs it then uses */
        uint32_t data;
    } event[FUZZ_EVENTS];
} Fuzz;

/* One that waits for another state machine, or that another waits for */
static uint16_t fuzz_meeting(GRand *r)
{
    unsigned a = g_rand_int(r) >> 16;
    /* A flag that all share, or that of each by its number */
    unsigned flag = a & 3 ? 4 : 0x14;
    unsigned level = a >> 2 & 1;
    unsigned delay = (a >> 3 & 1 ? 0 : a >> 4 & 3) << 8;

    switch (g_rand_int_range(r, 0, 9)) {
    case 0 ... 1:
        return IRQ_SET(flag) | delay;
    case 2:
        return IRQ_CLEAR(flag) | delay;
    case 3 ... 4:
        return IRQ_WAIT(flag) | delay;
    case 5 ... 6:
        return WAIT_IRQ(level, flag) | delay;
    case 7:
        return WAIT_PIN(level, (a >> 8) % FUZZ_PINS) | delay;
    default:
        return WAIT_GPIO(level, FUZZ_PIN + (a >> 8) % FUZZ_PINS) | delay;
    }
}

static uint16_t fuzz_instr(GRand *r, unsigned self, unsigned len)
{
    static const uint8_t out_to[] = { PINS, PINS, X, Y, TO_NULL, PINDIRS };
    static const uint8_t from[] = { PINS, X, Y, TO_NULL, STATUS, ISR, OSR };
    static const uint8_t to[] = { PINS, X, Y, ISR, OSR };
    unsigned a = g_rand_int(r) >> 16, b = g_rand_int(r) >> 16;
    unsigned delay = g_rand_int_range(r, 0, 32) << 8;

    switch (g_rand_int_range(r, 0, 14)) {
    case 0 ... 1:
        return JMP_X_DEC(self) | delay;
    case 2:
        return JMP_Y_DEC(self) | delay;
    case 3:
        return JMP(a % 4 ? b % len : self) | delay;
    case 4:
        return JMP_IF(a % 8, b % len) | delay;
    case 5 ... 6:
        return SET_(PINS, a % 32) | delay;
    case 7:
        return SET_(a % 2 ? X : Y, b % 32) | delay;
    case 8:
        return OUT(out_to[a % ARRAY_SIZE(out_to)], b % 32) | delay;
    case 9:
        return (a % 2 ? PULL : a % 4 ? PULL_NOBLOCK : PUSH_NOBLOCK) | delay;
    case 10:
        return IN(from[a % 4], b % 32) | delay;
    case 11:
        return (a % 4 ? WAIT_PIN(b % 2, a / 4 % FUZZ_PINS)
                      : WAIT_IRQ(b % 2, 4)) | delay;
    case 12:
        return (a % 2 ? IRQ_SET(4) : IRQ_CLEAR(4)) | delay;
    default:
        return MOV(to[a % ARRAY_SIZE(to)], from[b % ARRAY_SIZE(from)]) |
               (a / 8 % 3) << 3 | delay;
    }
}

static void fuzz_make(Fuzz *f, uint32_t seed)
{
    static const uint32_t regs[] = {
        0x004, 0x008, 0x00c, 0x040, 0x044, 0x0d8, 0x0f8,
    };
    static const uint32_t divs[] = {
        DIV(1, 0), DIV(1, 0), DIV(1, 128), DIV(2, 0), DIV(3, 0), DIV(7, 64),
    };
    g_autoptr(GRand) r = g_rand_new_with_seed(seed);
    bool meet = g_rand_boolean(r);
    uint32_t div = divs[g_rand_int_range(r, 0, ARRAY_SIZE(divs))];
    unsigned top = 32;

    f->num_sms = g_rand_int_range(r, meet ? 2 : 1, 5);
    for (int i = 0; i < f->num_sms; i++) {
        unsigned len = f->len[i] = g_rand_int_range(r, 2, 9);
        unsigned pins[3];

        for (int n = 0; n < len; n++) {
            f->instrs[i][n] = meet && g_rand_int_range(r, 0, 5) < 2
                              ? fuzz_meeting(r) : fuzz_instr(r, n, len);
        }
        for (int n = 0; n < 3; n++) {
            pins[n] = FUZZ_PIN + g_rand_int_range(r, 0, FUZZ_PINS - 2);
        }
        top -= len;             /* where the firmware puts it */
        f->config[i] = (Config) {
            .clkdiv = meet ? div
                           : divs[g_rand_int_range(r, 0, ARRAY_SIZE(divs))],
            .execctrl = WRAP(top, top + len - 1) | JMP_ON(pins[0]) |
                        (g_rand_boolean(r) ? SIDE_OPTIONAL : 0) |
                        (g_rand_int_range(r, 0, 5) ? 0 : SIDE_DIRS) | 1,
            .shiftctrl = (g_rand_boolean(r) ? AUTOPULL(32) : 0) |
                         (g_rand_boolean(r) ? AUTOPUSH(32) : 0) |
                         (g_rand_boolean(r) ? IN_RIGHT | OUT_RIGHT : 0),
            .pinctrl = OUT_PINS(pins[0], g_rand_int_range(r, 1, 3)) |
                       SET_PINS(pins[1], g_rand_int_range(r, 1, 3)) |
                       SIDE_PINS(pins[2], g_rand_int_range(r, 0, 3)) |
                       IN_PINS(FUZZ_PIN),
        };
    }
    for (int i = 0; i < FUZZ_EVENTS; i++) {
        f->event[i].wait = g_rand_int_range(r, 1, 6000);
        f->event[i].reg = regs[g_rand_int_range(r, 0, ARRAY_SIZE(regs))];
        f->event[i].sm = g_rand_int_range(r, 0, f->num_sms);
        f->event[i].data = g_rand_int(r) >>
                           (g_rand_boolean(r) ? 0 : 20 + i);
    }
}

/* Run it; the edges, and in @seen what the host read */
static GArray *fuzz_run(const Fuzz *f, bool shortcuts, bool look, GArray *seen)
{
    unsigned all = 0;
    PIOTest t;

    pio_test_init(&t, shortcuts ? "" : "-global rp1-pio.shortcuts=off");
    for (int i = 0; i < f->num_sms; i++) {
        int sm = setup(&t, f->instrs[i], f->len[i], f->config[i]);

        g_assert_cmpint(sm, ==, i);
        all |= BIT(sm);
    }
    setup_pins(&t, 0, FUZZ_PIN, FUZZ_PINS, true);
    g_assert_cmpint(pio16(&t, SM_ENABLE_SYNC, all), ==, 0);

    for (int i = 0; i < FUZZ_EVENTS; i++) {
        uint64_t fifo = PIO_FIFOS + 4 * f->event[i].sm;
        uint32_t args[] = { 0xf0000000 + f->event[i].reg, 4 };
        uint32_t value;

        qtest_clock_step(t.qts, f->event[i].wait);
        if (look) {
            qtest_memwrite(t.qts, SHMEM + 4, args, sizeof(args));
            qtest_writel(t.qts, SHMEM, (t.base + READ_HW) << 16 | sizeof(args));
            qtest_writel(t.qts, SYSCFG + SET + PROC_EVENTS, 1);
        }
        qtest_clock_step(t.qts, 12000);
        if (look) {
            g_assert_cmphex(qtest_readl(t.qts, SYSCFG + HOST_EVENTS) & 1, ==,
                            1);
            qtest_writel(t.qts, SYSCFG + CLR + HOST_EVENTS, 1);
            value = qtest_readl(t.qts, SHMEM + 8);
            g_array_append_val(seen, value);
        }
        qtest_clock_step(t.qts, 7000 - f->event[i].wait);
        for (int n = 0; n < 2; n++) {
            qtest_writel(t.qts, fifo, f->event[i].data);
            value = qtest_readl(t.qts, fifo + 0x10);
            g_array_append_val(seen, value);
        }
    }
    return pio_test_quit(&t);
}

static bool same_array(GArray *a, GArray *b, size_t size)
{
    return a->len == b->len && !memcmp(a->data, b->data, a->len * size);
}

static void test_shortcuts(void)
{
    unsigned num = g_test_quick() ? 100 : 10000;
    unsigned from = g_test_quick() ? 0 : g_test_rand_int_range(0, 1 << 30);
    unsigned with_edges = 0;

    for (unsigned seed = from; seed < from + num; seed++) {
        g_autoptr(GArray) edges = NULL;
        g_autoptr(GArray) looked = NULL;
        g_autoptr(GArray) each = NULL;
        GArray *seen[3];
        Fuzz f = { };

        for (int i = 0; i < 3; i++) {
            seen[i] = g_array_new(false, false, sizeof(uint32_t));
        }
        fuzz_make(&f, seed);
        edges = fuzz_run(&f, true, false, seen[0]);
        looked = fuzz_run(&f, true, true, seen[1]);
        each = fuzz_run(&f, false, true, seen[2]);
        with_edges += each->len > 0;

        /* What the host sees depends on when it looks: only the last two */
        if (!same_array(edges, each, sizeof(Edge)) ||
            !same_array(looked, each, sizeof(Edge)) ||
            !same_array(seen[1], seen[2], sizeof(uint32_t))) {
            for (int i = 0; i < MIN(edges->len, each->len); i++) {
                Edge *a = &g_array_index(edges, Edge, i);
                Edge *b = &g_array_index(each, Edge, i);

                if (memcmp(a, b, sizeof(*a))) {
                    g_printerr("edge %d: %" PRId64 " GPIO%u %d, not "
                               "%" PRId64 " GPIO%u %d\n", i, a->when, a->pin,
                               a->level, b->when, b->pin, b->level);
                    break;
                }
            }
            g_error("the program of seed %u: %u and %u edges, not %u", seed,
                    edges->len, looked->len, each->len);
        }
        for (int i = 0; i < 3; i++) {
            g_array_unref(seen[i]);
        }
    }
    /* Most do something, or the comparison would tell nothing */
    g_assert_cmpint(with_edges, >, num / 2);
}

/* The firmware waits for a FIFO's flags as long as it is told to */
static void test_flags_wait(void)
{
    static const uint16_t program[] = { PULL };
    PIOTest t;
    int64_t before;
    int sm;

    pio_test_init(&t, "");
    sm = setup(&t, program, 1, (Config) { .clkdiv = DIV(1, 0) });
    /* It does not run: no stall comes, and the answer waits for the time */
    before = qtest_clock_step(t.qts, 1);
    g_assert_cmphex(fifo_flags(&t, sm, FLAG_TXSTALL, false, 500), ==, 0);
    g_assert_cmpint(qtest_clock_step(t.qts, 1) - before, >=, 500000);

    enable(&t, sm, true);
    before = qtest_clock_step(t.qts, 1);
    g_assert_cmphex(fifo_flags(&t, sm, FLAG_TXSTALL, false, 500), ==,
                    FLAG_TXSTALL);
    g_assert_cmpint(qtest_clock_step(t.qts, 1) - before, <, 100000);
    g_array_unref(pio_test_quit(&t));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/rp1-pio/mailbox", test_mailbox);
    qtest_add_func("/rp1-pio/resources", test_resources);
    qtest_add_func("/rp1-pio/square", test_square);
    qtest_add_func("/rp1-pio/delay", test_delay);
    qtest_add_func("/rp1-pio/follow", test_follow);
    qtest_add_func("/rp1-pio/shift-out", test_shift_out);
    qtest_add_func("/rp1-pio/input", test_input);
    qtest_add_func("/rp1-pio/exec", test_exec);
    qtest_add_func("/rp1-pio/round", test_round);
    qtest_add_func("/rp1-pio/moving", test_moving);
    qtest_add_func("/rp1-pio/irq", test_irq);
    qtest_add_func("/rp1-pio/two", test_two);
    qtest_add_func("/rp1-pio/side-loop", test_side_loop);
    qtest_add_func("/rp1-pio/shared-pin", test_shared_pin);
    qtest_add_func("/rp1-pio/shared-flag", test_shared_flag);
    qtest_add_func("/rp1-pio/flag-race", test_flag_race);
    qtest_add_func("/rp1-pio/clock-error", test_clock_error);
    qtest_add_func("/rp1-pio/shortcuts", test_shortcuts);
    qtest_add_func("/rp1-pio/flags-wait", test_flags_wait);
    return g_test_run();
}
