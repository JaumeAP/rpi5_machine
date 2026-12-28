/*
 * Raspberry Pi RP1 programmable I/O
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Four state machines that run programs of up to 32 instructions, one or
 * more cycles of a 200 MHz clock each, on the pins of the 40-pin header.
 *
 * Sources: chapter 3 of the RP2040 datasheet, whose block this is, for the
 * instructions; the registers proc_pio.h describes in Raspberry Pi's piolib
 * (github.com/raspberrypi/utils), for the differences: FIFOs of 8 entries, a
 * register for each FIFO's DMA and the place of each; and Linux's
 * drivers/misc/rp1-pio.c (raspberrypi/linux rpi-6.18.y) for the window the
 * host has to the FIFOs.
 *
 * The programs run in steps of the "quantum", behind the machine's time, but
 * each instruction at the cycle it has, and each edge with its time (see
 * timed_irq.h). Whatever a program may depend on, as another pin or an
 * access to a FIFO, has them run up to it first. A loop of one instruction
 * that counts X or Y down, the usual long delay, is run at once, and one that
 * is stalled only looks again when something has changed.
 *
 * Unverified (PLAN.md P42): that a new level of an output is on the pin with
 * the cycle of its instruction, that of an input two cycles after, and that
 * the fractional divider rounds a tick down to a cycle. Not modelled: DMA,
 * OUT_STICKY, and the bypass of the synchronisers.
 */

#include "qemu/osdep.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/registerfields.h"
#include "hw/core/timed_irq.h"
#include "hw/misc/rp1_pio.h"
#include "hw/net/ptp_model.h"
#include "migration/vmstate.h"
#include "trace.h"

#define NS_PER_CYCLE            5
#define PPT_ONE                 1000000000000LL
#define TICK_SHIFT              8       /* of a cycle, in RP1PIOStateMachine */
#define SYNC_CYCLES             2
#define NEVER                   UINT64_MAX

FIELD(CLKDIV, FRAC, 8, 8)
FIELD(CLKDIV, INT, 16, 16)
#define CLKDIV_WMASK            0xffffff00

FIELD(EXECCTRL, STATUS_N, 0, 5)
FIELD(EXECCTRL, STATUS_SEL, 5, 1)
FIELD(EXECCTRL, WRAP_BOTTOM, 7, 5)
FIELD(EXECCTRL, WRAP_TOP, 12, 5)
FIELD(EXECCTRL, OUT_STICKY, 17, 1)
FIELD(EXECCTRL, INLINE_OUT_EN, 18, 1)
FIELD(EXECCTRL, OUT_EN_SEL, 19, 5)
FIELD(EXECCTRL, JMP_PIN, 24, 5)
FIELD(EXECCTRL, SIDE_PINDIR, 29, 1)
FIELD(EXECCTRL, SIDE_EN, 30, 1)
FIELD(EXECCTRL, EXEC_STALLED, 31, 1)
#define EXECCTRL_WMASK          0x7fffffbf
#define EXECCTRL_RESET          0x0001f000

FIELD(SHIFTCTRL, IN_SHIFTDIR, 18, 1)    /* 1 is right */
FIELD(SHIFTCTRL, OUT_SHIFTDIR, 19, 1)
FIELD(SHIFTCTRL, PUSH_THRESH, 20, 5)
FIELD(SHIFTCTRL, PULL_THRESH, 25, 5)
#define SHIFTCTRL_WMASK         0xffff0000
#define SHIFTCTRL_RESET         0x000c0000

FIELD(PINCTRL, OUT_BASE, 0, 5)
FIELD(PINCTRL, SET_BASE, 5, 5)
FIELD(PINCTRL, SIDESET_BASE, 10, 5)
FIELD(PINCTRL, IN_BASE, 15, 5)
FIELD(PINCTRL, OUT_COUNT, 20, 6)
FIELD(PINCTRL, SET_COUNT, 26, 3)
FIELD(PINCTRL, SIDESET_COUNT, 29, 3)
#define PINCTRL_RESET           0x14000000

#define DMACTRL_WMASK           0x80000f9f
#define DMACTRL_RESET           0x00000104

#define FDEBUG_WMASK            0x0f0f0f0f
#define INT_WMASK               0xfff

/* The instructions: RP2040 datasheet, section 3.4 */
FIELD(INSTR, OP, 13, 3)
FIELD(INSTR, DELAY_SIDE, 8, 5)
FIELD(INSTR, ARG, 5, 3)                 /* a condition, source or target */
FIELD(INSTR, VALUE, 0, 5)
enum {
    OP_JMP,
    OP_WAIT,
    OP_IN,
    OP_OUT,
    OP_PUSH_PULL,
    OP_MOV,
    OP_IRQ,
    OP_SET,
};
enum {
    JMP_ALWAYS,
    JMP_NOT_X,
    JMP_X_DEC,
    JMP_NOT_Y,
    JMP_Y_DEC,
    JMP_X_NE_Y,
    JMP_PIN,
    JMP_NOT_OSRE,
};
#define INSTR_IS_PULL           BIT(7)
#define INSTR_IF_THRESHOLD      BIT(6)
#define INSTR_BLOCK             BIT(5)
#define INSTR_WAIT_FOR_1        BIT(7)
#define INSTR_IRQ_CLEAR         BIT(6)
#define INSTR_IRQ_WAIT          BIT(5)
#define INSTR_IRQ_RELATIVE      BIT(4)

/* The sources and targets of IN, OUT, MOV and SET, which share these */
enum {
    PLACE_PINS = 0,
    PLACE_X = 1,
    PLACE_Y = 2,
    PLACE_NULL = 3,
    OUT_PINDIRS = 4,
    MOV_TO_EXEC = 4,
    PLACE_PC = 5,
    MOV_FROM_STATUS = 5,
    PLACE_ISR = 6,
    PLACE_OSR = 7,
    OUT_TO_EXEC = 7,
};

/* How an instruction did in a cycle */
typedef enum {
    DONE,
    JUMPED,                     /* done, and pc is where it is to be */
    RETRY,                      /* not done: the next cycle may do it */
    BLOCKED,                    /* and nothing will, until something changes */
} Outcome;

/*
 * The nanosecond in which a cycle begins, and the last cycle that has begun
 * in one. The clock is off by parts in 10^12, worth a nanosecond after a
 * while.
 */
static int64_t rp1_pio_cycle_ns(RP1PIOState *s, uint64_t cycle)
{
    return (__int128_t)cycle * NS_PER_CYCLE * PPT_ONE /
           (PPT_ONE + s->clock_error_ppt);
}

static uint64_t rp1_pio_cycle_at(RP1PIOState *s, int64_t ns)
{
    return (((__int128_t)ns + 1) * (PPT_ONE + s->clock_error_ppt) - 1) /
           (NS_PER_CYCLE * PPT_ONE);
}

static uint32_t rp1_pio_divider(RP1PIOStateMachine *sm)
{
    uint32_t div = sm->clkdiv >> TICK_SHIFT;

    /* An integer part of 0 is 65536, without a fraction */
    return FIELD_EX32(sm->clkdiv, CLKDIV, INT) ? div : 65536 << TICK_SHIFT;
}

/* The first clock enable of @sm in or after @cycle */
static uint64_t rp1_pio_tick(RP1PIOStateMachine *sm, uint64_t cycle)
{
    uint64_t from = cycle << TICK_SHIFT;

    if (from <= sm->phase) {
        return sm->phase;
    }
    return sm->phase + DIV_ROUND_UP(from - sm->phase, rp1_pio_divider(sm)) *
                       rp1_pio_divider(sm);
}

/* Something changed, which one that is blocked sees from @cycle on */
static void rp1_pio_wake(RP1PIOState *s, uint64_t cycle)
{
    for (int i = 0; i < RP1_PIO_NUM_SMS; i++) {
        RP1PIOStateMachine *sm = &s->sm[i];

        if (sm->blocked) {
            sm->blocked = false;
            sm->next = MAX(sm->next, rp1_pio_tick(sm, cycle));
        }
    }
}

static unsigned rp1_pio_tx_depth(RP1PIOStateMachine *sm)
{
    return sm->shiftctrl & RP1_PIO_FJOIN_TX ? 2 * RP1_PIO_FIFO_DEPTH :
           sm->shiftctrl & RP1_PIO_FJOIN_RX ? 0 : RP1_PIO_FIFO_DEPTH;
}

static unsigned rp1_pio_rx_depth(RP1PIOStateMachine *sm)
{
    return sm->shiftctrl & RP1_PIO_FJOIN_RX ? 2 * RP1_PIO_FIFO_DEPTH :
           sm->shiftctrl & RP1_PIO_FJOIN_TX ? 0 : RP1_PIO_FIFO_DEPTH;
}

static void rp1_pio_fifo_put(RP1PIOFifo *fifo, uint32_t value)
{
    assert(fifo->count < ARRAY_SIZE(fifo->data));
    fifo->data[(fifo->first + fifo->count++) % ARRAY_SIZE(fifo->data)] = value;
}

static uint32_t rp1_pio_fifo_get(RP1PIOFifo *fifo)
{
    uint32_t value = fifo->data[fifo->first % ARRAY_SIZE(fifo->data)];

    assert(fifo->count);
    fifo->first = (fifo->first + 1) % ARRAY_SIZE(fifo->data);
    fifo->count--;
    return value;
}

static uint32_t rp1_pio_intr(RP1PIOState *s)
{
    uint32_t intr = extract32(s->flags, 0, 4) << 8;

    for (int i = 0; i < RP1_PIO_NUM_SMS; i++) {
        RP1PIOStateMachine *sm = &s->sm[i];

        intr |= (sm->rx.count > 0) << i;
        intr |= (sm->tx.count < rp1_pio_tx_depth(sm)) << (4 + i);
    }
    return intr;
}

static uint32_t rp1_pio_ints(RP1PIOState *s, int n)
{
    return (rp1_pio_intr(s) & s->inte[n]) | s->intf[n];
}

static void rp1_pio_update_irq(RP1PIOState *s)
{
    for (int i = 0; i < RP1_PIO_NUM_IRQS; i++) {
        qemu_set_irq(s->irq[i], !!rp1_pio_ints(s, i));
    }
}

/* The pins whose level or direction is not what they were last told */
static uint32_t rp1_pio_pins_changed(RP1PIOState *s)
{
    return (s->oe ^ s->pins_oe) | ((s->out & s->oe) ^ s->pins_out);
}

/*
 * Tell the pins what has changed for them, with the time of the cycle: once,
 * when all that write to them in it have
 */
static void rp1_pio_update_pins(RP1PIOState *s)
{
    uint32_t oe = s->oe;
    uint32_t out = s->out & oe;
    uint32_t changed = rp1_pio_pins_changed(s);
    int64_t when;

    s->pins_oe = oe;
    s->pins_out = out;
    when = rp1_pio_cycle_ns(s, s->cycle);
    trace_rp1_pio_pins(when, out, oe);
    for (int pin = 0; pin < RP1_PIO_NUM_PINS; pin++) {
        if (extract32(changed, pin, 1)) {
            timed_irq_set(s->pin[pin], extract32(oe, pin, 1)
                                       ? extract32(out, pin, 1) : -1, when);
        }
    }
}

/* @count pins from @base on, which go round from 31 to 0 */
static uint32_t rp1_pio_pin_mask(unsigned base, unsigned count)
{
    return count ? rol32(MAKE_64BIT_MASK(0, MIN(count, 32)), base) : 0;
}

/* Set those to @value */
static void rp1_pio_set_pins(uint32_t *latch, unsigned base, unsigned count,
                             uint32_t value)
{
    uint32_t mask = rp1_pio_pin_mask(base, count);

    *latch = (*latch & ~mask) | (rol32(value, base) & mask);
}

static unsigned rp1_pio_threshold(uint32_t field)
{
    return field ? field : 32;
}

static unsigned rp1_pio_pull_threshold(RP1PIOStateMachine *sm)
{
    return rp1_pio_threshold(FIELD_EX32(sm->shiftctrl, SHIFTCTRL, PULL_THRESH));
}

static void rp1_pio_pull(RP1PIOStateMachine *sm)
{
    sm->osr = rp1_pio_fifo_get(&sm->tx);
    sm->osr_count = 0;
}

/* Autopull fills an empty OSR behind any instruction but OUT, which waits */
static void rp1_pio_refill(RP1PIOStateMachine *sm)
{
    if ((sm->shiftctrl & RP1_PIO_AUTOPULL) && sm->tx.count &&
        sm->osr_count >= rp1_pio_pull_threshold(sm)) {
        rp1_pio_pull(sm);
    }
}

static Outcome rp1_pio_push(RP1PIOState *s, int i, bool block)
{
    RP1PIOStateMachine *sm = &s->sm[i];

    if (sm->rx.count >= rp1_pio_rx_depth(sm)) {
        s->fdebug |= RP1_PIO_FDEBUG_RXSTALL(i);
        if (block) {
            return BLOCKED;
        }
    } else {
        rp1_pio_fifo_put(&sm->rx, sm->isr);
    }
    sm->isr = 0;
    sm->isr_count = 0;
    return DONE;
}

static void rp1_pio_force(RP1PIOStateMachine *sm, uint32_t instr)
{
    sm->forced = true;
    sm->forced_instr = instr & 0xffff;
}

static Outcome rp1_pio_jmp(RP1PIOState *s, int i, uint32_t instr)
{
    RP1PIOStateMachine *sm = &s->sm[i];
    bool jump = false;

    switch (FIELD_EX32(instr, INSTR, ARG)) {
    case JMP_ALWAYS:
        jump = true;
        break;
    case JMP_NOT_X:
        jump = !sm->x;
        break;
    case JMP_X_DEC:
        jump = sm->x--;
        break;
    case JMP_NOT_Y:
        jump = !sm->y;
        break;
    case JMP_Y_DEC:
        jump = sm->y--;
        break;
    case JMP_X_NE_Y:
        jump = sm->x != sm->y;
        break;
    case JMP_PIN:
        jump = extract32(s->input,
                         FIELD_EX32(sm->execctrl, EXECCTRL, JMP_PIN), 1);
        break;
    case JMP_NOT_OSRE:
        jump = sm->osr_count < rp1_pio_pull_threshold(sm);
        break;
    }
    if (!jump) {
        return DONE;
    }
    sm->pc = FIELD_EX32(instr, INSTR, VALUE);
    return JUMPED;
}

/* A flag that another state machine sets in this cycle stays (3.2.7) */
static void rp1_pio_clear_flag(RP1PIOState *s, uint32_t flag)
{
    s->flags &= ~flag | s->flags_set;
}

/* The flag an instruction names, of its own state machine's if relative */
static unsigned rp1_pio_flag(int i, uint32_t instr)
{
    unsigned n = extract32(instr, 0, 3);

    return instr & INSTR_IRQ_RELATIVE ? (n & 4) | ((n + i) & 3) : n;
}

static Outcome rp1_pio_wait(RP1PIOState *s, int i, uint32_t instr)
{
    RP1PIOStateMachine *sm = &s->sm[i];
    bool wanted = instr & INSTR_WAIT_FOR_1;
    unsigned n = FIELD_EX32(instr, INSTR, VALUE);

    switch (extract32(instr, 5, 2)) {
    case 1:
        n = (n + FIELD_EX32(sm->pinctrl, PINCTRL, IN_BASE)) % 32;
        /* fall through */
    case 0:
        return extract32(s->input, n, 1) == wanted ? DONE : BLOCKED;
    case 2:
        n = rp1_pio_flag(i, instr);
        if (extract32(s->flags_before, n, 1) != wanted) {
            return BLOCKED;
        }
        if (wanted) {
            rp1_pio_clear_flag(s, BIT(n));
        }
        return DONE;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "rp1-pio: WAIT for a reserved source\n");
        return DONE;
    }
}

static uint32_t rp1_pio_in_pins(RP1PIOState *s, RP1PIOStateMachine *sm)
{
    return ror32(s->input, FIELD_EX32(sm->pinctrl, PINCTRL, IN_BASE));
}

static Outcome rp1_pio_in(RP1PIOState *s, int i, uint32_t instr)
{
    RP1PIOStateMachine *sm = &s->sm[i];
    unsigned count = rp1_pio_threshold(FIELD_EX32(instr, INSTR, VALUE));
    uint32_t data = 0;

    /* A stall is that of the autopush: the bits are in already */
    if (!sm->stalled) {
        switch (FIELD_EX32(instr, INSTR, ARG)) {
        case PLACE_PINS:
            data = rp1_pio_in_pins(s, sm);
            break;
        case PLACE_X:
            data = sm->x;
            break;
        case PLACE_Y:
            data = sm->y;
            break;
        case PLACE_NULL:
            break;
        case PLACE_ISR:
            data = sm->isr;
            break;
        case PLACE_OSR:
            data = sm->osr;
            break;
        default:
            qemu_log_mask(LOG_GUEST_ERROR, "rp1-pio: IN of a reserved "
                          "source\n");
            break;
        }
        data &= MAKE_64BIT_MASK(0, count);
        if (FIELD_EX32(sm->shiftctrl, SHIFTCTRL, IN_SHIFTDIR)) {
            sm->isr = ((uint64_t)sm->isr >> count) | data << (32 - count);
        } else {
            sm->isr = (uint64_t)sm->isr << count | data;
        }
        sm->isr_count = MIN(sm->isr_count + count, 32);
    }
    if ((sm->shiftctrl & RP1_PIO_AUTOPUSH) && sm->isr_count >=
        rp1_pio_threshold(FIELD_EX32(sm->shiftctrl, SHIFTCTRL, PUSH_THRESH))) {
        return rp1_pio_push(s, i, true);
    }
    return DONE;
}

static void rp1_pio_out_pins(RP1PIOState *s, RP1PIOStateMachine *sm,
                             uint32_t *latch, uint32_t data)
{
    if (FIELD_EX32(sm->execctrl, EXECCTRL, INLINE_OUT_EN) &&
        !extract32(data, FIELD_EX32(sm->execctrl, EXECCTRL, OUT_EN_SEL), 1)) {
        return;
    }
    rp1_pio_set_pins(latch, FIELD_EX32(sm->pinctrl, PINCTRL, OUT_BASE),
                     FIELD_EX32(sm->pinctrl, PINCTRL, OUT_COUNT), data);
}

static Outcome rp1_pio_out(RP1PIOState *s, int i, uint32_t instr)
{
    RP1PIOStateMachine *sm = &s->sm[i];
    unsigned count = rp1_pio_threshold(FIELD_EX32(instr, INSTR, VALUE));
    uint32_t data;
    Outcome outcome = DONE;

    if ((sm->shiftctrl & RP1_PIO_AUTOPULL) &&
        sm->osr_count >= rp1_pio_pull_threshold(sm)) {
        if (sm->tx.count) {
            rp1_pio_pull(sm);
            return RETRY;
        }
        s->fdebug |= RP1_PIO_FDEBUG_TXSTALL(i);
        return BLOCKED;
    }

    if (FIELD_EX32(sm->shiftctrl, SHIFTCTRL, OUT_SHIFTDIR)) {
        data = sm->osr & MAKE_64BIT_MASK(0, count);
        sm->osr = (uint64_t)sm->osr >> count;
    } else {
        data = sm->osr >> (32 - count);
        sm->osr = (uint64_t)sm->osr << count;
    }
    sm->osr_count = MIN(sm->osr_count + count, 32);

    switch (FIELD_EX32(instr, INSTR, ARG)) {
    case PLACE_PINS:
        rp1_pio_out_pins(s, sm, &s->out, data);
        break;
    case PLACE_X:
        sm->x = data;
        break;
    case PLACE_Y:
        sm->y = data;
        break;
    case PLACE_NULL:
        break;
    case OUT_PINDIRS:
        rp1_pio_out_pins(s, sm, &s->oe, data);
        break;
    case PLACE_PC:
        sm->pc = data % RP1_PIO_NUM_INSTRS;
        outcome = JUMPED;
        break;
    case PLACE_ISR:
        sm->isr = data;
        sm->isr_count = count;
        break;
    case OUT_TO_EXEC:
        rp1_pio_force(sm, data);
        break;
    }
    return outcome;
}

static Outcome rp1_pio_push_pull(RP1PIOState *s, int i, uint32_t instr)
{
    RP1PIOStateMachine *sm = &s->sm[i];

    if (!(instr & INSTR_IS_PULL)) {
        if ((instr & INSTR_IF_THRESHOLD) && sm->isr_count <
            rp1_pio_threshold(FIELD_EX32(sm->shiftctrl, SHIFTCTRL,
                                         PUSH_THRESH))) {
            return DONE;
        }
        return rp1_pio_push(s, i, instr & INSTR_BLOCK);
    }

    /* With autopull, it only waits for an OSR that is not full */
    if ((instr & INSTR_IF_THRESHOLD || sm->shiftctrl & RP1_PIO_AUTOPULL) &&
        sm->osr_count < rp1_pio_pull_threshold(sm)) {
        return DONE;
    }
    if (sm->tx.count) {
        rp1_pio_pull(sm);
        return DONE;
    }
    if (instr & INSTR_BLOCK) {
        s->fdebug |= RP1_PIO_FDEBUG_TXSTALL(i);
        return BLOCKED;
    }
    sm->osr = sm->x;
    sm->osr_count = 0;
    return DONE;
}

static Outcome rp1_pio_mov(RP1PIOState *s, int i, uint32_t instr)
{
    RP1PIOStateMachine *sm = &s->sm[i];
    unsigned n = FIELD_EX32(sm->execctrl, EXECCTRL, STATUS_N);
    uint32_t data = 0;

    switch (extract32(instr, 0, 3)) {
    case PLACE_PINS:
        data = rp1_pio_in_pins(s, sm);
        break;
    case PLACE_X:
        data = sm->x;
        break;
    case PLACE_Y:
        data = sm->y;
        break;
    case PLACE_NULL:
        break;
    case MOV_FROM_STATUS:
        data = (FIELD_EX32(sm->execctrl, EXECCTRL, STATUS_SEL)
                ? sm->rx.count : sm->tx.count) < n ? UINT32_MAX : 0;
        break;
    case PLACE_ISR:
        data = sm->isr;
        break;
    case PLACE_OSR:
        data = sm->osr;
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "rp1-pio: MOV of a reserved source\n");
        break;
    }

    switch (extract32(instr, 3, 2)) {
    case 1:
        data = ~data;
        break;
    case 2:
        data = revbit32(data);
        break;
    }

    switch (FIELD_EX32(instr, INSTR, ARG)) {
    case PLACE_PINS:
        rp1_pio_out_pins(s, sm, &s->out, data);
        break;
    case PLACE_X:
        sm->x = data;
        break;
    case PLACE_Y:
        sm->y = data;
        break;
    case MOV_TO_EXEC:
        rp1_pio_force(sm, data);
        break;
    case PLACE_PC:
        sm->pc = data % RP1_PIO_NUM_INSTRS;
        return JUMPED;
    case PLACE_ISR:
        sm->isr = data;
        sm->isr_count = 0;
        break;
    case PLACE_OSR:
        sm->osr = data;
        sm->osr_count = 0;
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "rp1-pio: MOV to a reserved target\n");
        break;
    }
    return DONE;
}

static Outcome rp1_pio_irq(RP1PIOState *s, int i, uint32_t instr)
{
    RP1PIOStateMachine *sm = &s->sm[i];
    uint32_t flag = BIT(rp1_pio_flag(i, instr));

    if (instr & INSTR_IRQ_CLEAR) {
        rp1_pio_clear_flag(s, flag);
        return DONE;
    }
    if (!sm->irq_wait) {
        s->flags |= flag;
        s->flags_set |= flag;
        if (!(instr & INSTR_IRQ_WAIT)) {
            return DONE;
        }
        sm->irq_wait = true;
        return RETRY;
    }
    if (s->flags_before & flag) {
        return BLOCKED;
    }
    sm->irq_wait = false;
    return DONE;
}

static Outcome rp1_pio_set(RP1PIOState *s, int i, uint32_t instr)
{
    RP1PIOStateMachine *sm = &s->sm[i];
    unsigned base = FIELD_EX32(sm->pinctrl, PINCTRL, SET_BASE);
    unsigned count = FIELD_EX32(sm->pinctrl, PINCTRL, SET_COUNT);
    uint32_t data = FIELD_EX32(instr, INSTR, VALUE);

    switch (FIELD_EX32(instr, INSTR, ARG)) {
    case PLACE_PINS:
        rp1_pio_set_pins(&s->out, base, count, data);
        break;
    case PLACE_X:
        sm->x = data;
        break;
    case PLACE_Y:
        sm->y = data;
        break;
    case OUT_PINDIRS:
        rp1_pio_set_pins(&s->oe, base, count, data);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "rp1-pio: SET of a reserved target\n");
        break;
    }
    return DONE;
}

/* What an instruction's field for both gives: its delay, and its side-set */
static unsigned rp1_pio_delay(RP1PIOStateMachine *sm, uint32_t instr)
{
    unsigned side = MIN(FIELD_EX32(sm->pinctrl, PINCTRL, SIDESET_COUNT), 5);

    return FIELD_EX32(instr, INSTR, DELAY_SIDE) & (BIT(5 - side) - 1);
}

/* The pins that @instr sets on the side, in *@latch, which it makes *@pins */
static uint32_t rp1_pio_side_set(RP1PIOState *s, RP1PIOStateMachine *sm,
                                 uint32_t instr, uint32_t **latch,
                                 uint32_t *pins)
{
    unsigned side = MIN(FIELD_EX32(sm->pinctrl, PINCTRL, SIDESET_COUNT), 5);
    unsigned base = FIELD_EX32(sm->pinctrl, PINCTRL, SIDESET_BASE);
    uint32_t value = FIELD_EX32(instr, INSTR, DELAY_SIDE) >> (5 - side);

    /* The first bit may say whether the rest are for the pins */
    if (side && FIELD_EX32(sm->execctrl, EXECCTRL, SIDE_EN) &&
        !extract32(value, --side, 1)) {
        side = 0;
    }
    *latch = FIELD_EX32(sm->execctrl, EXECCTRL, SIDE_PINDIR) ? &s->oe : &s->out;
    *pins = **latch;
    rp1_pio_set_pins(pins, base, side, value);
    return rp1_pio_pin_mask(base, side);
}

/* Run a cycle of state machine @i, that is, an instruction or a stall */
static Outcome rp1_pio_execute(RP1PIOState *s, int i)
{
    static Outcome (*const ops[])(RP1PIOState *, int, uint32_t) = {
        [OP_JMP] = rp1_pio_jmp,
        [OP_WAIT] = rp1_pio_wait,
        [OP_IN] = rp1_pio_in,
        [OP_OUT] = rp1_pio_out,
        [OP_PUSH_PULL] = rp1_pio_push_pull,
        [OP_MOV] = rp1_pio_mov,
        [OP_IRQ] = rp1_pio_irq,
        [OP_SET] = rp1_pio_set,
    };
    RP1PIOStateMachine *sm = &s->sm[i];
    bool forced = sm->forced;
    uint32_t instr = forced ? sm->forced_instr : s->instr[sm->pc];
    unsigned op = FIELD_EX32(instr, INSTR, OP);
    bool first = !sm->stalled;
    uint32_t flags = s->flags;
    unsigned levels = sm->tx.count + sm->rx.count;
    uint32_t *latch, pins;
    Outcome outcome;

    sm->forced = false;
    outcome = ops[op](s, i, instr);
    /* After it: of both on one pin, the side-set is used (3.5.1) */
    if (first && rp1_pio_side_set(s, sm, instr, &latch, &pins)) {
        *latch = pins;
    }
    sm->stalled = outcome == RETRY || outcome == BLOCKED;
    /*
     * A flag that has changed in this cycle is seen in the next one, and the
     * wake for it is over: who has begun to wait since looks by itself
     */
    sm->blocked = outcome == BLOCKED && s->flags == s->flags_before;
    if (sm->stalled) {
        sm->forced = forced;
    } else {
        if (outcome == DONE && !forced) {
            sm->pc = sm->pc == FIELD_EX32(sm->execctrl, EXECCTRL, WRAP_TOP)
                     ? FIELD_EX32(sm->execctrl, EXECCTRL, WRAP_BOTTOM)
                     : (sm->pc + 1) % RP1_PIO_NUM_INSTRS;
        }
    }
    if (!sm->stalled || op != OP_OUT) {
        rp1_pio_refill(sm);
    }

    if (s->flags != flags) {
        rp1_pio_wake(s, s->cycle + 1);
    }
    if (s->flags != flags || sm->tx.count + sm->rx.count != levels) {
        rp1_pio_update_irq(s);
    }
    return outcome;
}

/* Whether a state machine other than @sm could change one of the pins @mask */
static bool rp1_pio_others_drive(RP1PIOState *s, RP1PIOStateMachine *sm,
                                 uint32_t mask)
{
    for (int i = 0; i < RP1_PIO_NUM_SMS; i++) {
        uint32_t c = s->sm[i].pinctrl;

        if (&s->sm[i] != sm && (s->sm[i].enabled || s->sm[i].forced) &&
            mask & (rp1_pio_pin_mask(FIELD_EX32(c, PINCTRL, OUT_BASE),
                                     FIELD_EX32(c, PINCTRL, OUT_COUNT)) |
                    rp1_pio_pin_mask(FIELD_EX32(c, PINCTRL, SET_BASE),
                                     FIELD_EX32(c, PINCTRL, SET_COUNT)) |
                    rp1_pio_pin_mask(FIELD_EX32(c, PINCTRL, SIDESET_BASE),
                                     FIELD_EX32(c, PINCTRL, SIDESET_COUNT)))) {
            return true;
        }
    }
    return false;
}

/*
 * The ticks for which @sm does nothing but go round one instruction, a jump
 * to itself; each round takes @round. It does something if its side-set has
 * yet to reach the pins, or has to be put back on them.
 */
static uint64_t rp1_pio_idle_ticks(RP1PIOState *s, RP1PIOStateMachine *sm,
                                   uint64_t *round)
{
    uint32_t instr = s->instr[sm->pc];
    uint32_t *latch, pins, side;
    uint64_t rounds;

    if (!s->shortcuts || sm->forced || sm->stalled ||
        FIELD_EX32(instr, INSTR, OP) != OP_JMP ||
        FIELD_EX32(instr, INSTR, VALUE) != sm->pc) {
        return 0;
    }
    switch (FIELD_EX32(instr, INSTR, ARG)) {
    case JMP_ALWAYS:
        rounds = BIT_ULL(32);
        break;
    case JMP_X_DEC:
        rounds = sm->x;
        break;
    case JMP_Y_DEC:
        rounds = sm->y;
        break;
    default:
        return 0;
    }
    side = rp1_pio_side_set(s, sm, instr, &latch, &pins);
    if (side && (pins != *latch || rp1_pio_others_drive(s, sm, side))) {
        return 0;
    }
    *round = (uint64_t)rp1_pio_divider(sm) * (1 + rp1_pio_delay(sm, instr));
    return rounds * *round;
}

/* Take in one go the rounds of such a loop that begin by the end of @until */
static void rp1_pio_skip(RP1PIOState *s, RP1PIOStateMachine *sm, uint64_t until)
{
    uint64_t round, end = (until + 1) << TICK_SHIFT;
    uint64_t idle = rp1_pio_idle_ticks(s, sm, &round);
    uint64_t rounds;

    if (!idle || sm->next >= end) {
        return;
    }
    rounds = DIV_ROUND_UP(MIN(idle, end - sm->next), round);
    sm->next += rounds * round;
    switch (FIELD_EX32(s->instr[sm->pc], INSTR, ARG)) {
    case JMP_X_DEC:
        sm->x -= rounds;
        break;
    case JMP_Y_DEC:
        sm->y -= rounds;
        break;
    }
}

static bool rp1_pio_active(RP1PIOStateMachine *sm)
{
    return (sm->enabled || sm->forced) && !sm->blocked;
}

/* The next cycle in which anything happens, and to whom: -1 is the inputs */
static uint64_t rp1_pio_next(RP1PIOState *s, int *who)
{
    uint64_t next = s->queue_len ? s->queue_cycle[0] : NEVER;

    *who = -1;
    for (int i = 0; i < RP1_PIO_NUM_SMS; i++) {
        if (rp1_pio_active(&s->sm[i]) &&
            s->sm[i].next >> TICK_SHIFT < next) {
            next = s->sm[i].next >> TICK_SHIFT;
            *who = i;
        }
    }
    return next;
}

static void rp1_pio_take_input(RP1PIOState *s)
{
    s->input = s->queue_input[0];
    s->queue_len--;
    memmove(s->queue_cycle, s->queue_cycle + 1,
            s->queue_len * sizeof(s->queue_cycle[0]));
    memmove(s->queue_input, s->queue_input + 1,
            s->queue_len * sizeof(s->queue_input[0]));
    rp1_pio_wake(s, s->cycle);
}

static void rp1_pio_begin_cycle(RP1PIOState *s, uint64_t cycle)
{
    s->cycle = cycle;
    s->flags_before = s->flags;
    s->flags_set = 0;
}

/* Run every cycle up to @until, with it */
static void rp1_pio_run(RP1PIOState *s, uint64_t until)
{
    uint64_t cycle;
    int i;

    assert(!s->running);
    if (until < s->cycle) {
        return;
    }
    s->running = true;
    while (true) {
        cycle = rp1_pio_next(s, &i);
        if (cycle > s->cycle && rp1_pio_pins_changed(s)) {
            /* All have run in this cycle. The inputs may be the next now */
            rp1_pio_update_pins(s);
            continue;
        }
        if (cycle > until) {
            break;
        }
        if (cycle > s->cycle) {
            rp1_pio_begin_cycle(s, cycle);
        }
        if (i < 0) {
            rp1_pio_take_input(s);
            continue;
        }
        RP1PIOStateMachine *sm = &s->sm[i];
        uint32_t instr = sm->forced ? sm->forced_instr : s->instr[sm->pc];
        uint32_t div = rp1_pio_divider(sm);
        Outcome outcome = rp1_pio_execute(s, i);

        if (!s->shortcuts) {
            sm->blocked = false;
        }
        /* What OUT EXEC and MOV EXEC start does not wait for their delay */
        sm->next += outcome >= RETRY || sm->forced
                    ? div : (uint64_t)div * (1 + rp1_pio_delay(sm, instr));
        rp1_pio_skip(s, sm, until);
    }
    if (until > s->cycle) {
        rp1_pio_begin_cycle(s, until);
    }
    s->running = false;
}

static void rp1_pio_schedule(RP1PIOState *s)
{
    uint64_t next = s->queue_len ? s->queue_cycle[0] : NEVER;

    for (int i = 0; i < RP1_PIO_NUM_SMS; i++) {
        RP1PIOStateMachine *sm = &s->sm[i];
        uint64_t round;

        if (rp1_pio_active(sm)) {
            next = MIN(next, (sm->next + rp1_pio_idle_ticks(s, sm, &round)) >>
                             TICK_SHIFT);
        }
    }
    if (next == NEVER) {
        timer_del(s->timer);
    } else {
        next = MAX(next, s->cycle + s->quantum / NS_PER_CYCLE);
        timer_mod(s->timer, rp1_pio_cycle_ns(s, next));
    }
}

/* Before anything that a program could see, or that sees what it does */
static void rp1_pio_catch_up(RP1PIOState *s)
{
    rp1_pio_run(s, rp1_pio_cycle_at(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)));
}

static void rp1_pio_tick_timer(void *opaque)
{
    RP1PIOState *s = opaque;

    rp1_pio_catch_up(s);
    rp1_pio_schedule(s);
}

/* The level the RP1 sees a pin at has changed */
static void rp1_pio_input_changed(Notifier *notifier, void *data)
{
    RP1PIOState *s = container_of(notifier, RP1PIOState, input_notifier);
    TimedEdge *edge = data;
    uint64_t cycle;

    if (edge->pin >= RP1_PIO_NUM_PINS) {
        return;
    }
    if (!s->running) {
        rp1_pio_run(s, rp1_pio_cycle_at(s, edge->when));
    }
    s->pads = deposit32(s->pads, edge->pin, 1, edge->level);
    cycle = s->cycle + SYNC_CYCLES;
    if (!s->queue_len || s->queue_cycle[s->queue_len - 1] != cycle) {
        assert(s->queue_len < RP1_PIO_INPUT_QUEUE);
        s->queue_cycle[s->queue_len++] = cycle;
    }
    s->queue_input[s->queue_len - 1] = s->pads;
    if (!s->running) {
        rp1_pio_schedule(s);
    }
}

static uint32_t rp1_pio_levels(RP1PIOState *s, unsigned shift, unsigned len)
{
    uint32_t value = 0;

    for (int i = 0; i < RP1_PIO_NUM_SMS; i++) {
        value |= extract32(s->sm[i].tx.count, shift, len) << (8 * i);
        value |= extract32(s->sm[i].rx.count, shift, len) << (8 * i + 4);
    }
    return value;
}

static uint32_t rp1_pio_fstat(RP1PIOState *s)
{
    uint32_t value = 0;

    for (int i = 0; i < RP1_PIO_NUM_SMS; i++) {
        RP1PIOStateMachine *sm = &s->sm[i];

        value |= sm->tx.count ? 0 : RP1_PIO_FSTAT_TXEMPTY(i);
        value |= sm->rx.count ? 0 : RP1_PIO_FSTAT_RXEMPTY(i);
        if (sm->tx.count >= rp1_pio_tx_depth(sm)) {
            value |= RP1_PIO_FSTAT_TXFULL(i);
        }
        if (sm->rx.count >= rp1_pio_rx_depth(sm)) {
            value |= RP1_PIO_FSTAT_RXFULL(i);
        }
    }
    return value;
}

static uint32_t rp1_pio_sm_read(RP1PIOState *s, int i, uint32_t reg)
{
    RP1PIOStateMachine *sm = &s->sm[i];

    switch (reg) {
    case RP1_PIO_SM_CLKDIV:
        return sm->clkdiv;
    case RP1_PIO_SM_EXECCTRL:
        return FIELD_DP32(sm->execctrl, EXECCTRL, EXEC_STALLED,
                          sm->forced && sm->stalled);
    case RP1_PIO_SM_SHIFTCTRL:
        return sm->shiftctrl;
    case RP1_PIO_SM_ADDR:
        return sm->pc;
    case RP1_PIO_SM_INSTR:
        return sm->forced ? sm->forced_instr : s->instr[sm->pc];
    case RP1_PIO_SM_PINCTRL:
        return sm->pinctrl;
    case RP1_PIO_SM_DMACTRL_TX:
    case RP1_PIO_SM_DMACTRL_RX:
        return sm->dmactrl[reg == RP1_PIO_SM_DMACTRL_RX];
    default:
        g_assert_not_reached();
    }
}

static uint32_t rp1_pio_do_read(RP1PIOState *s, uint32_t offset)
{
    int n;

    switch (offset) {
    case RP1_PIO_CTRL:
        return s->sm[0].enabled | s->sm[1].enabled << 1 |
               s->sm[2].enabled << 2 | s->sm[3].enabled << 3;
    case RP1_PIO_FSTAT:
        return rp1_pio_fstat(s);
    case RP1_PIO_FDEBUG:
        return s->fdebug;
    case RP1_PIO_FLEVEL:
        return rp1_pio_levels(s, 0, 4);
    case RP1_PIO_FLEVEL2:
        return rp1_pio_levels(s, 4, 1);
    case RP1_PIO_TXF(0) ... RP1_PIO_TXF(3):
    case RP1_PIO_SYNC_BYPASS:
        return 0;
    case RP1_PIO_RXF(0) ... RP1_PIO_RXF(3):
        n = (offset - RP1_PIO_RXF(0)) / 4;
        if (!s->sm[n].rx.count) {
            s->fdebug |= RP1_PIO_FDEBUG_RXUNDER(n);
            return 0;
        }
        rp1_pio_wake(s, s->cycle + 1);
        return rp1_pio_fifo_get(&s->sm[n].rx);
    case RP1_PIO_IRQ:
    case RP1_PIO_IRQ_FORCE:
        return s->flags;
    case RP1_PIO_DBG_PADOUT:
        return s->out;
    case RP1_PIO_DBG_PADOE:
        return s->oe;
    case RP1_PIO_DBG_CFGINFO:
        return RP1_PIO_NUM_INSTRS << 16 | RP1_PIO_NUM_SMS << 8 |
               RP1_PIO_FIFO_DEPTH;
    case RP1_PIO_INSTR_MEM(0) ... RP1_PIO_INSTR_MEM(31):
        return s->instr[(offset - RP1_PIO_INSTR_MEM(0)) / 4];
    case RP1_PIO_SM(0) ... RP1_PIO_SM(4) - 4:
        offset -= RP1_PIO_SM(0);
        return rp1_pio_sm_read(s, offset / 0x20, offset % 0x20);
    case RP1_PIO_INTR:
        return rp1_pio_intr(s);
    case RP1_PIO_INTE(0):
    case RP1_PIO_INTE(1):
        return s->inte[(offset - RP1_PIO_INTE(0)) / 12];
    case RP1_PIO_INTF(0):
    case RP1_PIO_INTF(1):
        return s->intf[(offset - RP1_PIO_INTF(0)) / 12];
    case RP1_PIO_INTS(0):
    case RP1_PIO_INTS(1):
        return rp1_pio_ints(s, (offset - RP1_PIO_INTS(0)) / 12);
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "rp1-pio: bad offset 0x%03x\n", offset);
        return 0;
    }
}

static void rp1_pio_restart(RP1PIOState *s, RP1PIOStateMachine *sm)
{
    sm->isr = 0;
    sm->isr_count = 0;
    sm->osr_count = 32;
    sm->forced = false;
    sm->stalled = false;
    sm->blocked = false;
    sm->irq_wait = false;
    sm->next = rp1_pio_tick(sm, s->cycle + 1);
}

static void rp1_pio_ctrl_write(RP1PIOState *s, uint32_t value)
{
    for (int i = 0; i < RP1_PIO_NUM_SMS; i++) {
        RP1PIOStateMachine *sm = &s->sm[i];

        if (value & RP1_PIO_CTRL_RESTART(i)) {
            rp1_pio_restart(s, sm);
        }
        if (value & RP1_PIO_CTRL_CLKDIV_RESTART(i)) {
            sm->phase = (s->cycle + 1) << TICK_SHIFT;
            sm->next = sm->phase;
        }
        if (extract32(value, i, 1) && !sm->enabled) {
            sm->next = MAX(sm->next, rp1_pio_tick(sm, s->cycle + 1));
        }
        sm->enabled = extract32(value, i, 1);
    }
}

static void rp1_pio_sm_write(RP1PIOState *s, int i, uint32_t reg,
                             uint32_t value)
{
    RP1PIOStateMachine *sm = &s->sm[i];
    uint32_t changed;

    switch (reg) {
    case RP1_PIO_SM_CLKDIV:
        /* The divider goes on from its next tick with the new value */
        sm->phase = rp1_pio_tick(sm, s->cycle + 1);
        sm->clkdiv = value & CLKDIV_WMASK;
        sm->next = MAX(sm->next, sm->phase);
        break;
    case RP1_PIO_SM_EXECCTRL:
        if (FIELD_EX32(value, EXECCTRL, OUT_STICKY)) {
            qemu_log_mask(LOG_UNIMP, "rp1-pio: OUT_STICKY is not modelled\n");
        }
        sm->execctrl = value & EXECCTRL_WMASK;
        break;
    case RP1_PIO_SM_SHIFTCTRL:
        value &= SHIFTCTRL_WMASK;
        changed = sm->shiftctrl ^ value;
        sm->shiftctrl = value;
        if (changed & (RP1_PIO_FJOIN_TX | RP1_PIO_FJOIN_RX)) {
            sm->tx.count = 0;
            sm->rx.count = 0;
        }
        break;
    case RP1_PIO_SM_ADDR:
        qemu_log_mask(LOG_GUEST_ERROR, "rp1-pio: write to a read-only "
                      "register\n");
        break;
    case RP1_PIO_SM_INSTR:
        /* At once, whatever the clock divider, in place of what is stalled */
        sm->stalled = false;
        sm->blocked = false;
        sm->irq_wait = false;
        rp1_pio_force(sm, value);
        s->running = true;
        if (rp1_pio_execute(s, i) >= RETRY || sm->forced) {
            sm->next = MAX(sm->next, rp1_pio_tick(sm, s->cycle + 1));
        }
        rp1_pio_update_pins(s);
        s->running = false;
        break;
    case RP1_PIO_SM_PINCTRL:
        sm->pinctrl = value;
        break;
    case RP1_PIO_SM_DMACTRL_TX:
    case RP1_PIO_SM_DMACTRL_RX:
        sm->dmactrl[reg == RP1_PIO_SM_DMACTRL_RX] = value & DMACTRL_WMASK;
        break;
    default:
        g_assert_not_reached();
    }
}

static void rp1_pio_do_write(RP1PIOState *s, uint32_t offset, uint32_t value)
{
    RP1PIOStateMachine *sm;
    int n;

    switch (offset) {
    case RP1_PIO_CTRL:
        rp1_pio_ctrl_write(s, value);
        break;
    case RP1_PIO_FDEBUG:
        s->fdebug &= ~(value & FDEBUG_WMASK);
        break;
    case RP1_PIO_TXF(0) ... RP1_PIO_TXF(3):
        n = (offset - RP1_PIO_TXF(0)) / 4;
        sm = &s->sm[n];
        if (sm->tx.count >= rp1_pio_tx_depth(sm)) {
            s->fdebug |= RP1_PIO_FDEBUG_TXOVER(n);
            break;
        }
        rp1_pio_fifo_put(&sm->tx, value);
        /* An OUT that waits for this takes it itself, in a cycle more */
        if (sm->enabled && !sm->blocked) {
            rp1_pio_refill(sm);
        }
        break;
    case RP1_PIO_IRQ:
        s->flags &= ~value;
        break;
    case RP1_PIO_IRQ_FORCE:
        s->flags |= value & 0xff;
        break;
    case RP1_PIO_SYNC_BYPASS:
        qemu_log_mask(LOG_UNIMP, "rp1-pio: the inputs' synchronisers cannot "
                      "be bypassed\n");
        break;
    case RP1_PIO_INSTR_MEM(0) ... RP1_PIO_INSTR_MEM(31):
        s->instr[(offset - RP1_PIO_INSTR_MEM(0)) / 4] = value & 0xffff;
        break;
    case RP1_PIO_SM(0) ... RP1_PIO_SM(4) - 4:
        offset -= RP1_PIO_SM(0);
        rp1_pio_sm_write(s, offset / 0x20, offset % 0x20, value);
        break;
    case RP1_PIO_INTE(0):
    case RP1_PIO_INTE(1):
        s->inte[(offset - RP1_PIO_INTE(0)) / 12] = value & INT_WMASK;
        break;
    case RP1_PIO_INTF(0):
    case RP1_PIO_INTF(1):
        s->intf[(offset - RP1_PIO_INTF(0)) / 12] = value & INT_WMASK;
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "rp1-pio: bad offset 0x%03x, or that "
                      "of a read-only register\n", offset);
        return;
    }
    rp1_pio_wake(s, s->cycle + 1);
}

uint32_t rp1_pio_read(RP1PIOState *s, uint32_t offset)
{
    uint32_t value;

    rp1_pio_catch_up(s);
    value = rp1_pio_do_read(s, offset);
    trace_rp1_pio_read(offset, value);
    rp1_pio_update_irq(s);
    rp1_pio_schedule(s);
    return value;
}

void rp1_pio_write(RP1PIOState *s, uint32_t offset, uint32_t value)
{
    rp1_pio_catch_up(s);
    trace_rp1_pio_write(offset, value);
    rp1_pio_do_write(s, offset, value);
    rp1_pio_update_irq(s);
    rp1_pio_schedule(s);
}

/* The window: a register for each TX FIFO, then one for each RX FIFO */
static uint64_t rp1_pio_mmio_read(void *opaque, hwaddr offset, unsigned size)
{
    int n = offset / 4 - RP1_PIO_NUM_SMS;

    if (n < 0 || n >= RP1_PIO_NUM_SMS) {
        qemu_log_mask(LOG_GUEST_ERROR, "rp1-pio: no FIFO to read at 0x%04"
                      HWADDR_PRIx "\n", offset);
        return 0;
    }
    return rp1_pio_read(RP1_PIO(opaque), RP1_PIO_RXF(n));
}

static void rp1_pio_mmio_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size)
{
    if (offset / 4 >= RP1_PIO_NUM_SMS) {
        qemu_log_mask(LOG_GUEST_ERROR, "rp1-pio: no FIFO to write at 0x%04"
                      HWADDR_PRIx "\n", offset);
        return;
    }
    rp1_pio_write(RP1_PIO(opaque), RP1_PIO_TXF(offset / 4), value);
}

static const MemoryRegionOps rp1_pio_ops = {
    .read = rp1_pio_mmio_read,
    .write = rp1_pio_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void rp1_pio_reset_enter(Object *obj, ResetType type)
{
    RP1PIOState *s = RP1_PIO(obj);
    uint64_t now = rp1_pio_cycle_at(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));

    memset(s->sm, 0, sizeof(s->sm));
    for (int i = 0; i < RP1_PIO_NUM_SMS; i++) {
        s->sm[i].clkdiv = 1 << R_CLKDIV_INT_SHIFT;
        s->sm[i].execctrl = EXECCTRL_RESET;
        s->sm[i].shiftctrl = SHIFTCTRL_RESET;
        s->sm[i].pinctrl = PINCTRL_RESET;
        s->sm[i].dmactrl[0] = DMACTRL_RESET;
        s->sm[i].dmactrl[1] = DMACTRL_RESET;
        s->sm[i].osr_count = 32;
        s->sm[i].phase = now << TICK_SHIFT;
    }
    memset(s->instr, 0, sizeof(s->instr));
    memset(s->inte, 0, sizeof(s->inte));
    memset(s->intf, 0, sizeof(s->intf));
    s->fdebug = 0;
    s->flags = 0;
    s->flags_before = 0;
    s->flags_set = 0;
    s->out = 0;
    s->oe = 0;
    s->cycle = now;
    s->input = s->pads;
    s->queue_len = 0;
    timer_del(s->timer);
}

static void rp1_pio_reset_hold(Object *obj, ResetType type)
{
    RP1PIOState *s = RP1_PIO(obj);

    s->running = true;
    rp1_pio_update_pins(s);
    s->running = false;
    rp1_pio_update_irq(s);
}

static void rp1_pio_realize(DeviceState *dev, Error **errp)
{
    RP1PIOState *s = RP1_PIO(dev);

    if (!s->gpio) {
        error_setg(errp, "the gpio property must be set");
        return;
    }
    if (s->clock_error_ppt < -PTP_CLOCK_MAX_ERROR_PPT ||
        s->clock_error_ppt > PTP_CLOCK_MAX_ERROR_PPT) {
        error_setg(errp, "clock-error-ppt is up to 10^9, a part in a thousand");
        return;
    }
    for (int i = 0; i < RP1_PIO_NUM_PINS; i++) {
        s->pin[i] = qdev_get_gpio_in_named(DEVICE(s->gpio), "func-out",
            RP1_GPIO_FUNC_OUT(i, RP1_PIO_GPIO_FUNC));
    }
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, rp1_pio_tick_timer, s);
    s->input_notifier.notify = rp1_pio_input_changed;
    notifier_list_add(&s->gpio->input_watchers, &s->input_notifier);
}

static void rp1_pio_init(Object *obj)
{
    RP1PIOState *s = RP1_PIO(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &rp1_pio_ops, s, "rp1.pio",
                          RP1_PIO_MMIO_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    for (int i = 0; i < RP1_PIO_NUM_IRQS; i++) {
        sysbus_init_irq(sbd, &s->irq[i]);
    }
}

static const Property rp1_pio_properties[] = {
    DEFINE_PROP_LINK("gpio", RP1PIOState, gpio, TYPE_RP1_GPIO, RP1GpioState *),
    DEFINE_PROP_INT64("clock-error-ppt", RP1PIOState, clock_error_ppt, 0),
    DEFINE_PROP_UINT32("quantum", RP1PIOState, quantum, 1000),
    DEFINE_PROP_BOOL("shortcuts", RP1PIOState, shortcuts, true),
};

static const VMStateDescription vmstate_rp1_pio_fifo = {
    .name = "rp1-pio-fifo",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(data, RP1PIOFifo, 2 * RP1_PIO_FIFO_DEPTH),
        VMSTATE_UINT32(first, RP1PIOFifo),
        VMSTATE_UINT32(count, RP1PIOFifo),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_rp1_pio_sm = {
    .name = "rp1-pio-sm",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(clkdiv, RP1PIOStateMachine),
        VMSTATE_UINT32(execctrl, RP1PIOStateMachine),
        VMSTATE_UINT32(shiftctrl, RP1PIOStateMachine),
        VMSTATE_UINT32(pinctrl, RP1PIOStateMachine),
        VMSTATE_UINT32_ARRAY(dmactrl, RP1PIOStateMachine, 2),
        VMSTATE_UINT32(pc, RP1PIOStateMachine),
        VMSTATE_STRUCT(tx, RP1PIOStateMachine, 1, vmstate_rp1_pio_fifo,
                       RP1PIOFifo),
        VMSTATE_STRUCT(rx, RP1PIOStateMachine, 1, vmstate_rp1_pio_fifo,
                       RP1PIOFifo),
        VMSTATE_BOOL(enabled, RP1PIOStateMachine),
        VMSTATE_UINT32(x, RP1PIOStateMachine),
        VMSTATE_UINT32(y, RP1PIOStateMachine),
        VMSTATE_UINT32(isr, RP1PIOStateMachine),
        VMSTATE_UINT32(osr, RP1PIOStateMachine),
        VMSTATE_UINT32(isr_count, RP1PIOStateMachine),
        VMSTATE_UINT32(osr_count, RP1PIOStateMachine),
        VMSTATE_UINT64(phase, RP1PIOStateMachine),
        VMSTATE_UINT64(next, RP1PIOStateMachine),
        VMSTATE_UINT32(forced_instr, RP1PIOStateMachine),
        VMSTATE_BOOL(forced, RP1PIOStateMachine),
        VMSTATE_BOOL(stalled, RP1PIOStateMachine),
        VMSTATE_BOOL(blocked, RP1PIOStateMachine),
        VMSTATE_BOOL(irq_wait, RP1PIOStateMachine),
        VMSTATE_END_OF_LIST()
    }
};

/* Nothing of a stream may index past an array */
static bool rp1_pio_post_load(void *opaque, int version_id, Error **errp)
{
    RP1PIOState *s = opaque;

    for (int i = 0; i < RP1_PIO_NUM_SMS; i++) {
        RP1PIOStateMachine *sm = &s->sm[i];

        if (sm->pc >= RP1_PIO_NUM_INSTRS ||
            sm->tx.count > rp1_pio_tx_depth(sm) ||
            sm->rx.count > rp1_pio_rx_depth(sm) ||
            sm->isr_count > 32 || sm->osr_count > 32) {
            error_setg(errp, "rp1-pio: state machine %d cannot be so", i);
            return false;
        }
        sm->tx.first %= ARRAY_SIZE(sm->tx.data);
        sm->rx.first %= ARRAY_SIZE(sm->rx.data);
    }
    if (s->queue_len >= RP1_PIO_INPUT_QUEUE) {
        error_setg(errp, "rp1-pio: too many inputs in the queue");
        return false;
    }
    return true;
}

static const VMStateDescription vmstate_rp1_pio = {
    .name = TYPE_RP1_PIO,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load_errp = rp1_pio_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(timer, RP1PIOState),
        VMSTATE_STRUCT_ARRAY(sm, RP1PIOState, RP1_PIO_NUM_SMS, 1,
                             vmstate_rp1_pio_sm, RP1PIOStateMachine),
        VMSTATE_UINT32_ARRAY(instr, RP1PIOState, RP1_PIO_NUM_INSTRS),
        VMSTATE_UINT32(fdebug, RP1PIOState),
        VMSTATE_UINT32(flags, RP1PIOState),
        VMSTATE_UINT32(flags_before, RP1PIOState),
        VMSTATE_UINT32(flags_set, RP1PIOState),
        VMSTATE_UINT32_ARRAY(inte, RP1PIOState, RP1_PIO_NUM_IRQS),
        VMSTATE_UINT32_ARRAY(intf, RP1PIOState, RP1_PIO_NUM_IRQS),
        VMSTATE_UINT32(out, RP1PIOState),
        VMSTATE_UINT32(oe, RP1PIOState),
        VMSTATE_UINT32(pins_out, RP1PIOState),
        VMSTATE_UINT32(pins_oe, RP1PIOState),
        VMSTATE_UINT64(cycle, RP1PIOState),
        VMSTATE_UINT32(input, RP1PIOState),
        VMSTATE_UINT32(pads, RP1PIOState),
        VMSTATE_UINT64_ARRAY(queue_cycle, RP1PIOState, RP1_PIO_INPUT_QUEUE),
        VMSTATE_UINT32_ARRAY(queue_input, RP1PIOState, RP1_PIO_INPUT_QUEUE),
        VMSTATE_UINT32(queue_len, RP1PIOState),
        VMSTATE_END_OF_LIST()
    }
};

static void rp1_pio_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.enter = rp1_pio_reset_enter;
    rc->phases.hold = rp1_pio_reset_hold;
    dc->realize = rp1_pio_realize;
    dc->vmsd = &vmstate_rp1_pio;
    dc->desc = "Raspberry Pi RP1 programmable I/O";
    /* Its pins are the RP1's */
    dc->user_creatable = false;
    device_class_set_props(dc, rp1_pio_properties);
}

static const TypeInfo rp1_pio_types[] = {
    {
        .name           = TYPE_RP1_PIO,
        .parent         = TYPE_SYS_BUS_DEVICE,
        .instance_size  = sizeof(RP1PIOState),
        .instance_init  = rp1_pio_init,
        .class_init     = rp1_pio_class_init,
    },
};

DEFINE_TYPES(rp1_pio_types)
