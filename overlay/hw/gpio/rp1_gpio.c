/*
 * Raspberry Pi RP1 GPIO
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The RP1's 54 pins, in banks of 28 (the 40-pin header), 6 and 20: their
 * function select, overrides and interrupts (IO_BANK), the registers that
 * drive and sample them (SYS_RIO) and their pads (PADS).
 *
 * Sources: the RP1 peripherals datasheet, sections 3.1 and 3.3, which
 * covers bank 0, and Linux's drivers/pinctrl/pinctrl-rp1.c (raspberrypi/linux
 * rpi-6.18.y), which uses the other two as the same blocks. Raspberry Pi's
 * pinctrl utility reads the levels of pins with any function from SYS_RIO.
 *
 * A pin is at the level the RP1 drives it to; else at the one a device
 * outside does; else at its pull's. With both pulls enabled the pad keeps
 * the pin's last level, and with none a pin nothing drives reads low.
 *
 * SYS_RIO drives pins, and so do the SPI controllers' chip selects. The other
 * functions' peripherals are connected by their QEMU back ends (a UART to
 * its chardev, whatever the pins say), so a pin given to one is not driven. The filtered events are the raw ones,
 * as the inputs have no glitches to filter.
 *
 * Unverified (PLAN.md P32): the pads' pulls after a reset, that the events
 * are those of the input before INOVER, and banks 1 and 2 having all of
 * bank 0's registers.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "qapi/qapi-builtin-type-infos.h"
#include "qapi/visitor.h"
#include "hw/core/irq.h"
#include "hw/core/registerfields.h"
#include "hw/core/timed_irq.h"
#include "hw/gpio/rp1_gpio.h"
#include "hw/misc/rp1_atomic.h"
#include "migration/vmstate.h"
#include "trace.h"

#define RP1_GPIO_BANK_SIZE      (4 * RP1_ATOMIC_ALIAS_SIZE)

/* IO_BANK: a STATUS and a CTRL for each pin, then the bank's interrupts */
FIELD(STATUS, OUTFROMPERI, 8, 1)
FIELD(STATUS, OUTTOPAD, 9, 1)
FIELD(STATUS, OEFROMPERI, 12, 1)
FIELD(STATUS, OETOPAD, 13, 1)
FIELD(STATUS, INFROMPAD, 17, 1)
FIELD(STATUS, INFILTERED, 18, 1)
FIELD(STATUS, INTOPERI, 19, 1)
FIELD(STATUS, IRQCOMBINED, 28, 1)
FIELD(STATUS, IRQTOPROC, 29, 1)

/* The events, at the same bits in STATUS and as enables in CTRL */
FIELD(EVENT, EDGE_LOW, 20, 1)
FIELD(EVENT, EDGE_HIGH, 21, 1)
FIELD(EVENT, LEVEL_LOW, 22, 1)
FIELD(EVENT, LEVEL_HIGH, 23, 1)
FIELD(EVENT, F_EDGE_LOW, 24, 1)
FIELD(EVENT, F_EDGE_HIGH, 25, 1)
FIELD(EVENT, DB_LEVEL_LOW, 26, 1)
FIELD(EVENT, DB_LEVEL_HIGH, 27, 1)
#define EVENTS_MASK             MAKE_64BIT_MASK(20, 8)

FIELD(CTRL, FUNCSEL, 0, 5)
FIELD(CTRL, F_M, 5, 7)
FIELD(CTRL, OUTOVER, 12, 2)
FIELD(CTRL, OEOVER, 14, 2)
FIELD(CTRL, INOVER, 16, 2)
FIELD(CTRL, IRQRESET, 28, 1)
FIELD(CTRL, IRQOVER, 30, 2)
#define CTRL_WMASK              0xcff3ffff
#define CTRL_RESET              (4 << R_CTRL_F_M_SHIFT | FUNCSEL_NULL)
#define FUNCSEL_SYS_RIO         5
#define FUNCSEL_NULL            0x1f

REG32(INTR,                     0x100)
/* INTE, INTF and INTS for each of proc0, proc1 and PCIe */
REG32(PROC0_INTE,               0x104)
REG32(PCIE_INTS,                0x124)
enum {
    REG_INTE,
    REG_INTF,
    REG_INTS,
    NUM_DEST_REGS,
};
#define DEST_PCIE               2

/* SYS_RIO */
REG32(RIO_OUT,                  0x00)
REG32(RIO_OE,                   0x04)
REG32(RIO_NOSYNC_IN,            0x08)
REG32(RIO_SYNC_IN,              0x0c)

/* PADS: VOLTAGE_SELECT, then one for each pin */
REG32(VOLTAGE_SELECT,           0x00)
REG32(PAD0,                     0x04)
FIELD(PAD, SCHMITT, 1, 1)
FIELD(PAD, PDE, 2, 1)
FIELD(PAD, PUE, 3, 1)
FIELD(PAD, DRIVE, 4, 2)
FIELD(PAD, IE, 6, 1)
FIELD(PAD, OD, 7, 1)
#define PAD_WMASK               0xff
#define PAD_RESET               (R_PAD_OD_MASK | 1 << R_PAD_DRIVE_SHIFT | \
                                 R_PAD_SCHMITT_MASK)

static const struct {
    unsigned first;
    unsigned num;
} rp1_gpio_banks[RP1_GPIO_NUM_BANKS] = {
    { 0, 28 },
    { 28, 6 },
    { 34, 20 },
};

static unsigned rp1_gpio_pin_bank(unsigned pin)
{
    return pin < 28 ? 0 : pin < 34 ? 1 : 2;
}

static uint32_t rp1_gpio_bank_mask(unsigned bank)
{
    return MAKE_64BIT_MASK(0, rp1_gpio_banks[bank].num);
}

/* A two-bit override field: pass, invert, low, high */
static bool rp1_gpio_override(uint32_t over, bool value)
{
    switch (over) {
    case 0:
        return value;
    case 1:
        return !value;
    default:
        return over == 3;
    }
}

static uint32_t rp1_gpio_status(RP1GpioState *s, unsigned pin)
{
    unsigned bank = rp1_gpio_pin_bank(pin);
    unsigned bit = pin - rp1_gpio_banks[bank].first;
    uint32_t ctrl = s->ctrl[pin];
    unsigned func = FIELD_EX32(ctrl, CTRL, FUNCSEL);
    bool out = false, oe = false;
    bool in = extract64(s->input, pin, 1);
    uint32_t status = s->edges[pin];
    bool irq;

    if (func == FUNCSEL_SYS_RIO) {
        out = extract32(s->rio_out[bank], bit, 1);
        oe = extract32(s->rio_oe[bank], bit, 1);
    } else if (func < RP1_GPIO_NUM_FUNCS) {
        out = extract64(s->func_level[func], pin, 1);
        oe = extract64(s->func_driven[func], pin, 1);
    }

    status = FIELD_DP32(status, STATUS, OUTFROMPERI, out);
    status = FIELD_DP32(status, STATUS, OUTTOPAD,
        rp1_gpio_override(FIELD_EX32(ctrl, CTRL, OUTOVER), out));
    status = FIELD_DP32(status, STATUS, OEFROMPERI, oe);
    /* OEOVER disables with 2 and enables with 3, as the others' low, high */
    status = FIELD_DP32(status, STATUS, OETOPAD,
        rp1_gpio_override(FIELD_EX32(ctrl, CTRL, OEOVER), oe));
    status = FIELD_DP32(status, STATUS, INFROMPAD, in);
    status = FIELD_DP32(status, STATUS, INFILTERED, in);
    status = FIELD_DP32(status, STATUS, INTOPERI,
                        extract64(s->to_peri, pin, 1));
    status |= in ? R_EVENT_LEVEL_HIGH_MASK | R_EVENT_DB_LEVEL_HIGH_MASK
                 : R_EVENT_LEVEL_LOW_MASK | R_EVENT_DB_LEVEL_LOW_MASK;

    irq = status & ctrl & EVENTS_MASK;
    status = FIELD_DP32(status, STATUS, IRQCOMBINED, irq);
    status = FIELD_DP32(status, STATUS, IRQTOPROC,
        rp1_gpio_override(FIELD_EX32(ctrl, CTRL, IRQOVER), irq));
    return status;
}

/* The level of @pin, given what drives it */
static bool rp1_gpio_pin_level(RP1GpioState *s, unsigned pin)
{
    uint32_t status = rp1_gpio_status(s, pin);
    uint32_t pad = s->pad[pin];

    if (FIELD_EX32(status, STATUS, OETOPAD) && !FIELD_EX32(pad, PAD, OD)) {
        return FIELD_EX32(status, STATUS, OUTTOPAD);
    }
    if (extract64(s->ext_driven, pin, 1)) {
        return extract64(s->ext_level, pin, 1);
    }
    if (FIELD_EX32(pad, PAD, PUE) && FIELD_EX32(pad, PAD, PDE)) {
        return extract64(s->level, pin, 1);
    }
    return FIELD_EX32(pad, PAD, PUE);
}

static uint32_t rp1_gpio_intr(RP1GpioState *s, unsigned bank)
{
    uint32_t intr = 0;

    for (unsigned i = 0; i < rp1_gpio_banks[bank].num; i++) {
        uint32_t status = rp1_gpio_status(s, rp1_gpio_banks[bank].first + i);

        intr |= FIELD_EX32(status, STATUS, IRQTOPROC) << i;
    }
    return intr;
}

static uint32_t rp1_gpio_ints(RP1GpioState *s, unsigned dest, unsigned bank)
{
    unsigned i = dest * RP1_GPIO_NUM_BANKS + bank;

    return (rp1_gpio_intr(s, bank) & s->inte[i]) | s->intf[i];
}

static void rp1_gpio_update_irq(RP1GpioState *s, unsigned bank)
{
    qemu_set_irq(s->irq[bank], !!rp1_gpio_ints(s, DEST_PCIE, bank));
}

static bool rp1_gpio_to_peri(RP1GpioState *s, unsigned pin)
{
    return rp1_gpio_override(FIELD_EX32(s->ctrl[pin], CTRL, INOVER),
                             extract64(s->input, pin, 1));
}

TimedPin rp1_gpio_get_pin(RP1GpioState *s, unsigned pin)
{
    return (TimedPin) {
        .watchers = &s->watchers,
        .number = pin,
        .drive = qdev_get_gpio_in(DEVICE(s), pin),
        .level = extract64(s->level, pin, 1),
    };
}

/* Work out the pin's level again, and latch the edges that makes */
static void rp1_gpio_update_level(RP1GpioState *s, unsigned pin)
{
    bool level = rp1_gpio_pin_level(s, pin);
    bool in = level && FIELD_EX32(s->pad[pin], PAD, IE);

    if (level != extract64(s->level, pin, 1)) {
        trace_rp1_gpio_pin(pin, level);
        s->level = deposit64(s->level, pin, 1, level);
        qemu_set_irq(s->pin[pin], level);
        notifier_list_notify(&s->watchers, &(TimedEdge) {
            .pin = pin,
            .level = level,
            .when = timed_irq_when(),
        });
    }
    if (in != extract64(s->input, pin, 1)) {
        s->input = deposit64(s->input, pin, 1, in);
        s->edges[pin] |= in ? R_EVENT_EDGE_HIGH_MASK | R_EVENT_F_EDGE_HIGH_MASK
                            : R_EVENT_EDGE_LOW_MASK | R_EVENT_F_EDGE_LOW_MASK;
    }
    in = rp1_gpio_to_peri(s, pin);
    if (in != extract64(s->to_peri, pin, 1)) {
        s->to_peri = deposit64(s->to_peri, pin, 1, in);
        notifier_list_notify(&s->input_watchers, &(TimedEdge) {
            .pin = pin,
            .level = in,
            .when = timed_irq_when(),
        });
    }
}

static void rp1_gpio_update_pin(RP1GpioState *s, unsigned pin)
{
    rp1_gpio_update_level(s, pin);
    rp1_gpio_update_irq(s, rp1_gpio_pin_bank(pin));
}

static void rp1_gpio_update_bank(RP1GpioState *s, unsigned bank)
{
    for (unsigned i = 0; i < rp1_gpio_banks[bank].num; i++) {
        rp1_gpio_update_level(s, rp1_gpio_banks[bank].first + i);
    }
    rp1_gpio_update_irq(s, bank);
}

/* A device outside drives the pin, or with a negative @level stops to */
static void rp1_gpio_set_input(void *opaque, int pin, int level)
{
    RP1GpioState *s = RP1_GPIO(opaque);

    s->ext_driven = deposit64(s->ext_driven, pin, 1, level >= 0);
    s->ext_level = deposit64(s->ext_level, pin, 1, level > 0);
    rp1_gpio_update_pin(s, pin);
}

static void rp1_gpio_set_func_out(void *opaque, int n, int level)
{
    RP1GpioState *s = RP1_GPIO(opaque);
    unsigned pin = n % RP1_GPIO_NUM_PINS;
    unsigned func = n / RP1_GPIO_NUM_PINS;

    s->func_driven[func] = deposit64(s->func_driven[func], pin, 1, level >= 0);
    s->func_level[func] = deposit64(s->func_level[func], pin, 1, level > 0);
    rp1_gpio_update_pin(s, pin);
}

static void rp1_gpio_bad_offset(const char *block, hwaddr offset)
{
    qemu_log_mask(LOG_GUEST_ERROR, "rp1-gpio: %s: bad offset 0x%05"
                  HWADDR_PRIx "\n", block, offset);
}

static void rp1_gpio_read_only(const char *block, hwaddr offset)
{
    qemu_log_mask(LOG_GUEST_ERROR, "rp1-gpio: %s: write to read-only register"
                  " 0x%05" HWADDR_PRIx "\n", block, offset);
}

static uint64_t rp1_gpio_io_bank_read(void *opaque, hwaddr offset,
                                      unsigned size)
{
    RP1GpioState *s = RP1_GPIO(opaque);
    unsigned bank = offset / RP1_GPIO_BANK_SIZE;
    hwaddr reg = rp1_atomic_reg(offset);
    uint32_t value = 0;

    if (reg / 8 < rp1_gpio_banks[bank].num) {
        unsigned pin = rp1_gpio_banks[bank].first + reg / 8;

        value = reg % 8 ? s->ctrl[pin] : rp1_gpio_status(s, pin);
    } else if (reg == A_INTR) {
        value = rp1_gpio_intr(s, bank);
    } else if (reg >= A_PROC0_INTE && reg <= A_PCIE_INTS) {
        unsigned n = (reg - A_PROC0_INTE) / 4;
        unsigned dest = n / NUM_DEST_REGS;
        unsigned i = dest * RP1_GPIO_NUM_BANKS + bank;

        switch (n % NUM_DEST_REGS) {
        case REG_INTE:
            value = s->inte[i];
            break;
        case REG_INTF:
            value = s->intf[i];
            break;
        case REG_INTS:
            value = rp1_gpio_ints(s, dest, bank);
            break;
        }
    } else {
        rp1_gpio_bad_offset("IO_BANK", offset);
    }

    trace_rp1_gpio_read("IO_BANK", offset, value);
    return value;
}

static void rp1_gpio_io_bank_write(void *opaque, hwaddr offset, uint64_t value,
                                   unsigned size)
{
    RP1GpioState *s = RP1_GPIO(opaque);
    unsigned bank = offset / RP1_GPIO_BANK_SIZE;
    RP1Atomic op = rp1_atomic_op(offset);
    hwaddr reg = rp1_atomic_reg(offset);

    trace_rp1_gpio_write("IO_BANK", offset, value);

    if (reg / 8 < rp1_gpio_banks[bank].num) {
        unsigned pin = rp1_gpio_banks[bank].first + reg / 8;

        if (reg % 8 == 0) {
            rp1_gpio_read_only("IO_BANK", offset);
            return;
        }
        value = rp1_atomic_apply(op, s->ctrl[pin], value);
        s->ctrl[pin] = value & CTRL_WMASK;
        if (FIELD_EX32(value, CTRL, IRQRESET)) {
            s->edges[pin] = 0;
        }
        rp1_gpio_update_pin(s, pin);
    } else if (reg >= A_PROC0_INTE && reg <= A_PCIE_INTS) {
        unsigned n = (reg - A_PROC0_INTE) / 4;
        unsigned i = n / NUM_DEST_REGS * RP1_GPIO_NUM_BANKS + bank;
        uint32_t *p;

        if (n % NUM_DEST_REGS == REG_INTS) {
            rp1_gpio_read_only("IO_BANK", offset);
            return;
        }
        p = n % NUM_DEST_REGS == REG_INTE ? &s->inte[i] : &s->intf[i];
        *p = rp1_atomic_apply(op, *p, value) & rp1_gpio_bank_mask(bank);
        rp1_gpio_update_irq(s, bank);
    } else if (reg == A_INTR) {
        rp1_gpio_read_only("IO_BANK", offset);
    } else {
        rp1_gpio_bad_offset("IO_BANK", offset);
    }
}

static uint64_t rp1_gpio_rio_read(void *opaque, hwaddr offset, unsigned size)
{
    RP1GpioState *s = RP1_GPIO(opaque);
    unsigned bank = offset / RP1_GPIO_BANK_SIZE;
    uint32_t value = 0;

    switch (rp1_atomic_reg(offset)) {
    case A_RIO_OUT:
        value = s->rio_out[bank];
        break;
    case A_RIO_OE:
        value = s->rio_oe[bank];
        break;
    case A_RIO_NOSYNC_IN:
    case A_RIO_SYNC_IN:
        for (unsigned i = 0; i < rp1_gpio_banks[bank].num; i++) {
            uint32_t status = rp1_gpio_status(s,
                                              rp1_gpio_banks[bank].first + i);

            value |= FIELD_EX32(status, STATUS, INTOPERI) << i;
        }
        break;
    default:
        rp1_gpio_bad_offset("SYS_RIO", offset);
        break;
    }

    trace_rp1_gpio_read("SYS_RIO", offset, value);
    return value;
}

static void rp1_gpio_rio_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size)
{
    RP1GpioState *s = RP1_GPIO(opaque);
    unsigned bank = offset / RP1_GPIO_BANK_SIZE;
    RP1Atomic op = rp1_atomic_op(offset);
    uint32_t *p;

    trace_rp1_gpio_write("SYS_RIO", offset, value);

    switch (rp1_atomic_reg(offset)) {
    case A_RIO_OUT:
        p = &s->rio_out[bank];
        break;
    case A_RIO_OE:
        p = &s->rio_oe[bank];
        break;
    case A_RIO_NOSYNC_IN:
    case A_RIO_SYNC_IN:
        rp1_gpio_read_only("SYS_RIO", offset);
        return;
    default:
        rp1_gpio_bad_offset("SYS_RIO", offset);
        return;
    }
    *p = rp1_atomic_apply(op, *p, value) & rp1_gpio_bank_mask(bank);
    rp1_gpio_update_bank(s, bank);
}

static uint64_t rp1_gpio_pads_read(void *opaque, hwaddr offset, unsigned size)
{
    RP1GpioState *s = RP1_GPIO(opaque);
    unsigned bank = offset / RP1_GPIO_BANK_SIZE;
    hwaddr reg = rp1_atomic_reg(offset);
    uint32_t value = 0;

    if (reg == A_VOLTAGE_SELECT) {
        value = s->voltage[bank];
    } else if (reg / 4 - R_PAD0 < rp1_gpio_banks[bank].num) {
        value = s->pad[rp1_gpio_banks[bank].first + reg / 4 - R_PAD0];
    } else {
        rp1_gpio_bad_offset("PADS", offset);
    }

    trace_rp1_gpio_read("PADS", offset, value);
    return value;
}

static void rp1_gpio_pads_write(void *opaque, hwaddr offset, uint64_t value,
                                unsigned size)
{
    RP1GpioState *s = RP1_GPIO(opaque);
    unsigned bank = offset / RP1_GPIO_BANK_SIZE;
    RP1Atomic op = rp1_atomic_op(offset);
    hwaddr reg = rp1_atomic_reg(offset);

    trace_rp1_gpio_write("PADS", offset, value);

    if (reg == A_VOLTAGE_SELECT) {
        s->voltage[bank] = rp1_atomic_apply(op, s->voltage[bank], value) & 1;
    } else if (reg / 4 - R_PAD0 < rp1_gpio_banks[bank].num) {
        unsigned pin = rp1_gpio_banks[bank].first + reg / 4 - R_PAD0;

        s->pad[pin] = rp1_atomic_apply(op, s->pad[pin], value) & PAD_WMASK;
        rp1_gpio_update_pin(s, pin);
    } else {
        rp1_gpio_bad_offset("PADS", offset);
    }
}

#define RP1_GPIO_OPS(_block)                                \
    static const MemoryRegionOps rp1_gpio_##_block##_ops = { \
        .read = rp1_gpio_##_block##_read,                   \
        .write = rp1_gpio_##_block##_write,                 \
        .endianness = DEVICE_LITTLE_ENDIAN,                 \
        .valid = {                                          \
            .min_access_size = 4,                           \
            .max_access_size = 8,                           \
        },                                                  \
        .impl = {                                           \
            .min_access_size = 4,                           \
            .max_access_size = 4,                           \
        },                                                  \
    }

RP1_GPIO_OPS(io_bank);
RP1_GPIO_OPS(rio);
RP1_GPIO_OPS(pads);

/* The pull the pin has after a reset, on the header as on a BCM2711 */
static uint32_t rp1_gpio_reset_pull(unsigned pin)
{
    return pin <= 8 ? R_PAD_PUE_MASK : R_PAD_PDE_MASK;
}

static void rp1_gpio_reset_enter(Object *obj, ResetType type)
{
    RP1GpioState *s = RP1_GPIO(obj);

    memset(s->edges, 0, sizeof(s->edges));
    memset(s->rio_out, 0, sizeof(s->rio_out));
    memset(s->rio_oe, 0, sizeof(s->rio_oe));
    memset(s->inte, 0, sizeof(s->inte));
    memset(s->intf, 0, sizeof(s->intf));
    memset(s->voltage, 0, sizeof(s->voltage));
    for (unsigned pin = 0; pin < RP1_GPIO_NUM_PINS; pin++) {
        s->ctrl[pin] = CTRL_RESET;
        s->pad[pin] = PAD_RESET | rp1_gpio_reset_pull(pin);
    }
    /* The input buffers are off: no edge comes of the pins' new levels */
    s->input = 0;
}

static void rp1_gpio_reset_hold(Object *obj, ResetType type)
{
    RP1GpioState *s = RP1_GPIO(obj);

    for (unsigned bank = 0; bank < RP1_GPIO_NUM_BANKS; bank++) {
        rp1_gpio_update_bank(s, bank);
    }
}

static void rp1_gpio_pin_get(Object *obj, Visitor *v, const char *name,
                             void *opaque, Error **errp)
{
    RP1GpioState *s = RP1_GPIO(obj);
    char *str = (char *)(extract64(s->level, (uintptr_t)opaque, 1) ? "high"
                                                                   : "low");

    visit_type_str(v, name, &str, errp);
}

static void rp1_gpio_pin_set(Object *obj, Visitor *v, const char *name,
                             void *opaque, Error **errp)
{
    g_autofree char *str = NULL;
    int level;

    if (!visit_type_str(v, name, &str, errp)) {
        return;
    }
    if (g_str_equal(str, "low")) {
        level = 0;
    } else if (g_str_equal(str, "high")) {
        level = 1;
    } else if (g_str_equal(str, "open")) {
        level = -1;
    } else {
        error_setg(errp, "%s must be low, high or open", name);
        return;
    }
    rp1_gpio_set_input(obj, (uintptr_t)opaque, level);
}

static void rp1_gpio_init(Object *obj)
{
    RP1GpioState *s = RP1_GPIO(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->io_bank, obj, &rp1_gpio_io_bank_ops, s,
                          "rp1.io-bank", RP1_GPIO_REGION_SIZE);
    memory_region_init_io(&s->rio, obj, &rp1_gpio_rio_ops, s, "rp1.sys-rio",
                          RP1_GPIO_REGION_SIZE);
    memory_region_init_io(&s->pads, obj, &rp1_gpio_pads_ops, s, "rp1.pads",
                          RP1_GPIO_REGION_SIZE);
    sysbus_init_mmio(sbd, &s->io_bank);
    sysbus_init_mmio(sbd, &s->rio);
    sysbus_init_mmio(sbd, &s->pads);
    for (unsigned bank = 0; bank < RP1_GPIO_NUM_BANKS; bank++) {
        sysbus_init_irq(sbd, &s->irq[bank]);
    }
    notifier_list_init(&s->watchers);
    notifier_list_init(&s->input_watchers);
    qdev_init_gpio_in(DEVICE(obj), rp1_gpio_set_input, RP1_GPIO_NUM_PINS);
    qdev_init_gpio_in_named(DEVICE(obj), rp1_gpio_set_func_out, "func-out",
                            RP1_GPIO_NUM_FUNCS * RP1_GPIO_NUM_PINS);
    qdev_init_gpio_out(DEVICE(obj), s->pin, RP1_GPIO_NUM_PINS);

    for (uintptr_t pin = 0; pin < RP1_GPIO_NUM_PINS; pin++) {
        g_autofree char *name = g_strdup_printf("gpio%u", (unsigned)pin);

        object_property_add(obj, name, "str", &str_type_info,
                            rp1_gpio_pin_get, rp1_gpio_pin_set, NULL,
                            (void *)pin);
    }
}

static int rp1_gpio_post_load(void *opaque, int version_id)
{
    RP1GpioState *s = RP1_GPIO(opaque);

    for (unsigned pin = 0; pin < RP1_GPIO_NUM_PINS; pin++) {
        s->to_peri = deposit64(s->to_peri, pin, 1, rp1_gpio_to_peri(s, pin));
    }
    return 0;
}

static const VMStateDescription vmstate_rp1_gpio = {
    .name = TYPE_RP1_GPIO,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = rp1_gpio_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(ctrl, RP1GpioState, RP1_GPIO_NUM_PINS),
        VMSTATE_UINT32_ARRAY(edges, RP1GpioState, RP1_GPIO_NUM_PINS),
        VMSTATE_UINT32_ARRAY(pad, RP1GpioState, RP1_GPIO_NUM_PINS),
        VMSTATE_UINT32_ARRAY(rio_out, RP1GpioState, RP1_GPIO_NUM_BANKS),
        VMSTATE_UINT32_ARRAY(rio_oe, RP1GpioState, RP1_GPIO_NUM_BANKS),
        VMSTATE_UINT32_ARRAY(inte, RP1GpioState,
                             RP1_GPIO_NUM_DESTS * RP1_GPIO_NUM_BANKS),
        VMSTATE_UINT32_ARRAY(intf, RP1GpioState,
                             RP1_GPIO_NUM_DESTS * RP1_GPIO_NUM_BANKS),
        VMSTATE_UINT32_ARRAY(voltage, RP1GpioState, RP1_GPIO_NUM_BANKS),
        VMSTATE_UINT64(ext_driven, RP1GpioState),
        VMSTATE_UINT64(ext_level, RP1GpioState),
        VMSTATE_UINT64_ARRAY(func_driven, RP1GpioState, RP1_GPIO_NUM_FUNCS),
        VMSTATE_UINT64_ARRAY(func_level, RP1GpioState, RP1_GPIO_NUM_FUNCS),
        VMSTATE_UINT64(level, RP1GpioState),
        VMSTATE_UINT64(input, RP1GpioState),
        VMSTATE_END_OF_LIST()
    }
};

static void rp1_gpio_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.enter = rp1_gpio_reset_enter;
    rc->phases.hold = rp1_gpio_reset_hold;
    dc->vmsd = &vmstate_rp1_gpio;
    dc->desc = "Raspberry Pi RP1 GPIO";
}

static const TypeInfo rp1_gpio_types[] = {
    {
        .name           = TYPE_RP1_GPIO,
        .parent         = TYPE_SYS_BUS_DEVICE,
        .instance_size  = sizeof(RP1GpioState),
        .instance_init  = rp1_gpio_init,
        .class_init     = rp1_gpio_class_init,
    },
};

DEFINE_TYPES(rp1_gpio_types)
