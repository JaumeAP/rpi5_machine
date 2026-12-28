/*
 * Raspberry Pi RP1 firmware, as the host sees it
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The RP1's own processors run a firmware that answers the host's requests.
 * Those of the programmable I/O are the ones there are: its registers are on
 * those processors' bus, out of the host's reach. This is that firmware's
 * end of the conversation, not a model of the processors.
 *
 * The host writes a request in the last 256 bytes of the shared SRAM and
 * rings a doorbell in SYSCFG; the answer comes in the same place, with
 * another doorbell, an interrupt.
 *
 * Sources: Linux's drivers/mailbox/rp1-mailbox.c, drivers/firmware/
 * rp1-fw.c, drivers/misc/rp1-pio.c and rp1-fw-pio.h (raspberrypi/linux
 * rpi-6.18.y) for the doorbells, the messages and the requests; and the
 * functions of the same names of the Pico SDK for what each does to the
 * registers.
 *
 * Unverified (PLAN.md P43): that the firmware does what the SDK does,
 * the error codes, and how long it takes.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/rp1_atomic.h"
#include "hw/misc/rp1_firmware.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "trace.h"

/* SYSCFG */
#define SYSCFG_SIZE             0x4000
#define PROC_EVENTS             0x08
#define HOST_EVENTS             0x0c
#define HOST_EVENT_IRQ_EN       0x10
#define HOST_EVENT_IRQ          0x14
#define EVENT_FIRMWARE          BIT(0)

/* The registers of the pins' bank 0: see rp1_gpio.c */
#define IO_BANK_CTRL(pin)       (0x0d0004 + (pin) * 8)
#define  CTRL_FUNCSEL_MASK      0x1f
#define  CTRL_FILTER_4          (4 << 5)
#define  CTRL_OUTOVER_SHIFT     12
#define  CTRL_OEOVER_SHIFT      14
#define  CTRL_INOVER_SHIFT      16
#define  FUNCSEL_SYS_RIO        5
#define SYS_RIO_OUT_CLR         0x0e3000
#define SYS_RIO_OE_CLR          0x0e3004
#define PADS_PIN(pin)           (0x0f0004 + (pin) * 4)
#define  PAD_PDE                BIT(2)
#define  PAD_PUE                BIT(3)
#define  PAD_DRIVE_SHIFT        4
#define  PAD_IE                 BIT(6)
#define  PAD_OD                 BIT(7)

/* Where the RP1's processors see the PIO's registers */
#define PROC_PIO_BASE           0xf0000000
#define PROC_PIO_SIZE           0x168

/* Requests: op << 16 | length of what follows, then that */
enum {
    GET_FIRMWARE_VERSION = 1,
    GET_FEATURE = 2,
    /* What GET_FEATURE says the PIO's are counted from: ours to choose */
    PIO_BASE = 0x100,
};
#define FEATURE_PIO             0x50494f20      /* "PIO " */

enum {
    PIO_CAN_ADD_PROGRAM,
    PIO_ADD_PROGRAM,
    PIO_REMOVE_PROGRAM,
    PIO_CLEAR_INSTR_MEM,
    PIO_SM_CLAIM,
    PIO_SM_UNCLAIM,
    PIO_SM_IS_CLAIMED,
    PIO_SM_INIT,
    PIO_SM_SET_CONFIG,
    PIO_SM_EXEC,
    PIO_SM_CLEAR_FIFOS,
    PIO_SM_SET_CLKDIV,
    PIO_SM_SET_PINS,
    PIO_SM_SET_PINDIRS,
    PIO_SM_SET_ENABLED,
    PIO_SM_RESTART,
    PIO_SM_CLKDIV_RESTART,
    PIO_SM_ENABLE_SYNC,
    PIO_SM_PUT,
    PIO_SM_GET,
    PIO_SM_SET_DMACTRL,
    PIO_GPIO_INIT,
    PIO_GPIO_SET_FUNCTION,
    PIO_GPIO_SET_PULLS,
    PIO_GPIO_SET_OUTOVER,
    PIO_GPIO_SET_INOVER,
    PIO_GPIO_SET_OEOVER,
    PIO_GPIO_SET_INPUT_ENABLED,
    PIO_GPIO_SET_DRIVE_STRENGTH,
    PIO_READ_HW,
    PIO_WRITE_HW,
    PIO_SM_FIFO_STATE,
    PIO_SM_DRAIN_TX,
    PIO_SM_GET_FLAGS,
    PIO_SM_GET_DMACTRL,
    PIO_SET_IRQN_SOURCE_MASK_ENABLED,
    PIO_INTERRUPT_GET,
    PIO_INTERRUPT_CLEAR,
    PIO_NUM_OPS,
};
#define ORIGIN_ANY              0xffff

/* Linux's error numbers, whatever the host's are */
#define FW_EAGAIN               11
#define FW_EBUSY                16
#define FW_EINVAL               22
#define FW_ENOSPC               28
#define FW_EOPNOTSUPP           95

/* The flags of PIO_SM_GET_FLAGS, and the bits in FDEBUG of machine 0 */
static const struct {
    uint32_t flag;
    uint32_t fdebug;
} fifo_flags[] = {
    { 0x1, RP1_PIO_FDEBUG_TXSTALL(0) },
    { 0x2, RP1_PIO_FDEBUG_RXSTALL(0) },
    { 0x4, RP1_PIO_FDEBUG_TXOVER(0) },
    { 0x8, RP1_PIO_FDEBUG_RXUNDER(0) },
};

/* Between two looks at the flags that a request waits for */
#define FLAGS_POLL_NS           10000

/* What PIO_SM_INIT and others can do in one go of the PIO's memory */
#define JMP(addr)               (addr)
#define PULL_NOBLOCK            0x8080
#define OUT_NULL_32             0x6060

typedef struct Request {
    uint8_t data[RP1_FIRMWARE_SHMEM_SIZE - 4];
    uint32_t len;
    /* The answer: a status, or data after a first word that is 0 */
    uint8_t reply[RP1_FIRMWARE_SHMEM_SIZE - 4];
    uint32_t reply_len;
} Request;

static uint16_t arg16(Request *r, unsigned offset)
{
    return lduw_le_p(r->data + offset);
}

static uint32_t arg32(Request *r, unsigned offset)
{
    return ldl_le_p(r->data + offset);
}

static void reply32(Request *r, uint32_t value)
{
    assert(r->reply_len + 4 <= sizeof(r->reply));
    stl_le_p(r->reply + r->reply_len, value);
    r->reply_len += 4;
}

static uint32_t periph_read(RP1FirmwareState *s, hwaddr addr)
{
    return address_space_ldl_le(&s->periph_as, addr, MEMTXATTRS_UNSPECIFIED,
                                NULL);
}

static void periph_write(RP1FirmwareState *s, hwaddr addr, uint32_t value)
{
    address_space_stl_le(&s->periph_as, addr, value, MEMTXATTRS_UNSPECIFIED,
                         NULL);
}

static void periph_update(RP1FirmwareState *s, hwaddr addr, uint32_t mask,
                          uint32_t value)
{
    periph_write(s, addr, (periph_read(s, addr) & ~mask) | value);
}

static uint32_t sm_read(RP1FirmwareState *s, unsigned sm, uint32_t reg)
{
    return rp1_pio_read(s->pio, RP1_PIO_SM(sm) + reg);
}

static void sm_write(RP1FirmwareState *s, unsigned sm, uint32_t reg,
                     uint32_t value)
{
    rp1_pio_write(s->pio, RP1_PIO_SM(sm) + reg, value);
}

/* Where a program fits, from the top down as the SDK does, or -1 */
static int firmware_find_space(RP1FirmwareState *s, unsigned len,
                               unsigned origin)
{
    uint32_t mask = MAKE_64BIT_MASK(0, len);
    int first = origin == ORIGIN_ANY ? 0 : origin;
    int last = origin == ORIGIN_ANY ? RP1_PIO_NUM_INSTRS - len : origin;

    if (!len || len > RP1_PIO_NUM_INSTRS || last + len > RP1_PIO_NUM_INSTRS) {
        return -1;
    }
    for (int offset = last; offset >= first; offset--) {
        if (!(s->used_instrs & mask << offset)) {
            return offset;
        }
    }
    return -1;
}

static int firmware_add_program(RP1FirmwareState *s, Request *r)
{
    unsigned len = arg16(r, 0);
    int offset = firmware_find_space(s, len, arg16(r, 2));

    if (offset < 0) {
        return -FW_ENOSPC;
    }
    for (int i = 0; i < len; i++) {
        uint32_t instr = arg16(r, 4 + 2 * i);

        /* A program's jumps are from its start */
        if (instr >> 13 == 0) {
            instr += offset;
        }
        rp1_pio_write(s->pio, RP1_PIO_INSTR_MEM(offset + i), instr);
    }
    s->used_instrs |= (uint32_t)MAKE_64BIT_MASK(0, len) << offset;
    return offset;
}

static int firmware_remove_program(RP1FirmwareState *s, Request *r)
{
    unsigned len = arg16(r, 0), origin = arg16(r, 2);

    if (!len || len > RP1_PIO_NUM_INSTRS ||
        origin + len > RP1_PIO_NUM_INSTRS) {
        return -FW_EINVAL;
    }
    s->used_instrs &= ~((uint32_t)MAKE_64BIT_MASK(0, len) << origin);
    return 0;
}

static int firmware_claim(RP1FirmwareState *s, uint32_t mask)
{
    if (!mask) {
        int sm = cto32(s->claimed_sms);

        if (sm >= RP1_PIO_NUM_SMS) {
            return -FW_EBUSY;
        }
        s->claimed_sms |= BIT(sm);
        return sm;
    }
    if (s->claimed_sms & mask) {
        return -FW_EBUSY;
    }
    s->claimed_sms |= mask;
    return 0;
}

static void firmware_set_enabled(RP1FirmwareState *s, uint32_t mask,
                                 bool enabled, uint32_t extra)
{
    uint32_t ctrl = rp1_pio_read(s->pio, RP1_PIO_CTRL);

    ctrl = enabled ? ctrl | mask : ctrl & ~mask;
    rp1_pio_write(s->pio, RP1_PIO_CTRL, ctrl | extra);
}

static void firmware_set_config(RP1FirmwareState *s, unsigned sm, Request *r)
{
    sm_write(s, sm, RP1_PIO_SM_CLKDIV, arg32(r, 4));
    sm_write(s, sm, RP1_PIO_SM_EXECCTRL, arg32(r, 8));
    sm_write(s, sm, RP1_PIO_SM_SHIFTCTRL, arg32(r, 12));
    sm_write(s, sm, RP1_PIO_SM_PINCTRL, arg32(r, 16));
}

/* A change of FJOIN empties both FIFOs, and so does one and back */
static void firmware_clear_fifos(RP1FirmwareState *s, unsigned sm)
{
    uint32_t shiftctrl = sm_read(s, sm, RP1_PIO_SM_SHIFTCTRL);

    sm_write(s, sm, RP1_PIO_SM_SHIFTCTRL, shiftctrl ^ RP1_PIO_FJOIN_RX);
    sm_write(s, sm, RP1_PIO_SM_SHIFTCTRL, shiftctrl);
}

static void firmware_sm_init(RP1FirmwareState *s, unsigned sm, Request *r)
{
    firmware_set_enabled(s, BIT(sm), false, 0);
    firmware_set_config(s, sm, r);
    firmware_clear_fifos(s, sm);
    rp1_pio_write(s->pio, RP1_PIO_FDEBUG, 0x01010101 << sm);
    firmware_set_enabled(s, 0, false, RP1_PIO_CTRL_RESTART(sm));
    firmware_set_enabled(s, 0, false, RP1_PIO_CTRL_CLKDIV_RESTART(sm));
    sm_write(s, sm, RP1_PIO_SM_INSTR, JMP(arg16(r, 2) % RP1_PIO_NUM_INSTRS));
}

static void firmware_drain_tx(RP1FirmwareState *s, unsigned sm)
{
    uint32_t instr = sm_read(s, sm, RP1_PIO_SM_SHIFTCTRL) & RP1_PIO_AUTOPULL
                     ? OUT_NULL_32 : PULL_NOBLOCK;

    /* Each takes an entry, or fills an OSR that the next one empties */
    for (int i = 0; i < 4 * RP1_PIO_FIFO_DEPTH &&
         !(rp1_pio_read(s->pio, RP1_PIO_FSTAT) & RP1_PIO_FSTAT_TXEMPTY(sm));
         i++) {
        sm_write(s, sm, RP1_PIO_SM_INSTR, instr);
    }
}

/*
 * The SDK has a state machine set five pins at a time, each time with an
 * instruction: with these its PINCTRL is another for a moment.
 */
static void firmware_set_latch(RP1FirmwareState *s, unsigned sm,
                               uint32_t values, uint32_t mask, bool dirs)
{
    uint32_t pinctrl = sm_read(s, sm, RP1_PIO_SM_PINCTRL);
    uint32_t execctrl = sm_read(s, sm, RP1_PIO_SM_EXECCTRL);

    sm_write(s, sm, RP1_PIO_SM_EXECCTRL, execctrl & ~BIT(17) /* sticky */);
    for (int pin = 0; pin < RP1_PIO_NUM_PINS; pin++) {
        if (extract32(mask, pin, 1)) {
            /* SET_COUNT 1, SET_BASE the pin; set pins or pindirs */
            sm_write(s, sm, RP1_PIO_SM_PINCTRL, 1 << 26 | pin << 5);
            sm_write(s, sm, RP1_PIO_SM_INSTR, 0xe000 | (dirs ? 4 << 5 : 0) |
                                              extract32(values, pin, 1));
        }
    }
    sm_write(s, sm, RP1_PIO_SM_PINCTRL, pinctrl);
    sm_write(s, sm, RP1_PIO_SM_EXECCTRL, execctrl);
}

static int firmware_exec(RP1FirmwareState *s, unsigned sm, Request *r)
{
    unsigned blocking = r->data[4];

    /* 3 asks whether the instruction of a 2 has ended */
    if (blocking != 3) {
        sm_write(s, sm, RP1_PIO_SM_INSTR, arg16(r, 2));
    }
    if (blocking && sm_read(s, sm, RP1_PIO_SM_EXECCTRL) & BIT(31)) {
        return -FW_EAGAIN;
    }
    return 0;
}

static int firmware_put(RP1FirmwareState *s, unsigned sm, Request *r)
{
    if (r->data[2] &&
        rp1_pio_read(s->pio, RP1_PIO_FSTAT) & RP1_PIO_FSTAT_TXFULL(sm)) {
        return -FW_EAGAIN;
    }
    rp1_pio_write(s->pio, RP1_PIO_TXF(sm), arg32(r, 4));
    return 0;
}

static int firmware_get(RP1FirmwareState *s, unsigned sm, Request *r)
{
    if (r->data[2] &&
        rp1_pio_read(s->pio, RP1_PIO_FSTAT) & RP1_PIO_FSTAT_RXEMPTY(sm)) {
        return -FW_EAGAIN;
    }
    reply32(r, 0);
    reply32(r, rp1_pio_read(s->pio, RP1_PIO_RXF(sm)));
    return 0;
}

static void firmware_fifo_state(RP1FirmwareState *s, unsigned sm, Request *r)
{
    bool tx = r->data[2];
    unsigned shift = 8 * sm + (tx ? 0 : 4);
    uint32_t fstat = rp1_pio_read(s->pio, RP1_PIO_FSTAT);
    uint32_t level =
        extract32(rp1_pio_read(s->pio, RP1_PIO_FLEVEL), shift, 4) |
        extract32(rp1_pio_read(s->pio, RP1_PIO_FLEVEL2), shift, 1) << 4;
    bool empty = fstat & (tx ? RP1_PIO_FSTAT_TXEMPTY(sm)
                             : RP1_PIO_FSTAT_RXEMPTY(sm));
    bool full = fstat & (tx ? RP1_PIO_FSTAT_TXFULL(sm)
                            : RP1_PIO_FSTAT_RXFULL(sm));

    reply32(r, 0);
    reply32(r, level | empty << 16 | full << 24);
}

/* False if the answer has to wait */
static bool firmware_get_flags(RP1FirmwareState *s, unsigned sm, Request *r)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint32_t fdebug = rp1_pio_read(s->pio, RP1_PIO_FDEBUG);
    uint32_t wanted = arg32(r, 4), timeout = arg32(r, 8);
    uint32_t flags = 0, clear = 0;

    for (int i = 0; i < ARRAY_SIZE(fifo_flags); i++) {
        if ((wanted & fifo_flags[i].flag) &&
            (fdebug & fifo_flags[i].fdebug << sm)) {
            flags |= fifo_flags[i].flag;
            clear |= fifo_flags[i].fdebug << sm;
        }
    }
    if (!flags && timeout) {
        if (!s->flags_until) {
            s->flags_until = now + timeout * 1000LL;
        }
        if (now < s->flags_until) {
            return false;
        }
    }
    s->flags_until = 0;
    if (r->data[2]) {
        rp1_pio_write(s->pio, RP1_PIO_FDEBUG, clear);
    }
    reply32(r, 0);
    reply32(r, flags);
    return true;
}

static int firmware_read_hw(RP1FirmwareState *s, Request *r)
{
    uint32_t addr = arg32(r, 0), len = arg32(r, 4);

    if (addr % 4 || len % 4 || len > sizeof(r->reply) - 4 ||
        addr < PROC_PIO_BASE || addr - PROC_PIO_BASE + len > PROC_PIO_SIZE) {
        qemu_log_mask(LOG_UNIMP, "rp1-firmware: read of %u bytes at 0x%08x, "
                      "which is not the PIO's\n", len, addr);
        return -FW_EINVAL;
    }
    reply32(r, 0);
    for (uint32_t i = 0; i < len; i += 4) {
        reply32(r, rp1_pio_read(s->pio, addr - PROC_PIO_BASE + i));
    }
    return 0;
}

static int firmware_write_hw(RP1FirmwareState *s, Request *r)
{
    uint32_t addr = arg32(r, 0), len = r->len - 4;

    if (r->len < 4 || addr % 4 || len % 4 || addr < PROC_PIO_BASE ||
        addr - PROC_PIO_BASE + len > PROC_PIO_SIZE) {
        qemu_log_mask(LOG_UNIMP, "rp1-firmware: write of %u bytes at 0x%08x, "
                      "which is not the PIO's\n", len, addr);
        return -FW_EINVAL;
    }
    for (uint32_t i = 0; i < len; i += 4) {
        rp1_pio_write(s->pio, addr - PROC_PIO_BASE + i, arg32(r, 4 + i));
    }
    return 0;
}

static int firmware_gpio(RP1FirmwareState *s, unsigned op, Request *r)
{
    unsigned pin = arg16(r, 0), value = arg16(r, 2);

    if (pin >= RP1_PIO_NUM_PINS) {
        return -FW_EINVAL;
    }
    switch (op) {
    case PIO_GPIO_INIT:
        periph_write(s, SYS_RIO_OE_CLR, BIT(pin));
        periph_write(s, SYS_RIO_OUT_CLR, BIT(pin));
        value = FUNCSEL_SYS_RIO;
        /* fall through */
    case PIO_GPIO_SET_FUNCTION:
        periph_update(s, PADS_PIN(pin), PAD_OD, PAD_IE);
        periph_write(s, IO_BANK_CTRL(pin),
                     CTRL_FILTER_4 | (value & CTRL_FUNCSEL_MASK));
        break;
    case PIO_GPIO_SET_PULLS:
        periph_update(s, PADS_PIN(pin), PAD_PUE | PAD_PDE,
                      (r->data[2] ? PAD_PUE : 0) | (r->data[3] ? PAD_PDE : 0));
        break;
    case PIO_GPIO_SET_OUTOVER:
        periph_update(s, IO_BANK_CTRL(pin), 3 << CTRL_OUTOVER_SHIFT,
                      (value & 3) << CTRL_OUTOVER_SHIFT);
        break;
    case PIO_GPIO_SET_INOVER:
        periph_update(s, IO_BANK_CTRL(pin), 3 << CTRL_INOVER_SHIFT,
                      (value & 3) << CTRL_INOVER_SHIFT);
        break;
    case PIO_GPIO_SET_OEOVER:
        periph_update(s, IO_BANK_CTRL(pin), 3 << CTRL_OEOVER_SHIFT,
                      (value & 3) << CTRL_OEOVER_SHIFT);
        break;
    case PIO_GPIO_SET_INPUT_ENABLED:
        periph_update(s, PADS_PIN(pin), PAD_IE, value ? PAD_IE : 0);
        break;
    case PIO_GPIO_SET_DRIVE_STRENGTH:
        periph_update(s, PADS_PIN(pin), 3 << PAD_DRIVE_SHIFT,
                      (value & 3) << PAD_DRIVE_SHIFT);
        break;
    }
    return 0;
}

/* The status, unless there is data in the reply; false: not answered yet */
static bool firmware_pio(RP1FirmwareState *s, unsigned op, Request *r, int *rc)
{
    uint32_t mask = arg16(r, 0);
    unsigned sm = mask;
    uint32_t inte;
    int n;

    *rc = 0;
    switch (op) {
    case PIO_SM_CLAIM ... PIO_SM_IS_CLAIMED:
    case PIO_SM_SET_ENABLED ... PIO_SM_ENABLE_SYNC:
        if (mask >> RP1_PIO_NUM_SMS) {
            *rc = -FW_EINVAL;
            return true;
        }
        break;
    case PIO_SM_INIT ... PIO_SM_SET_PINDIRS:
    case PIO_SM_PUT ... PIO_SM_SET_DMACTRL:
    case PIO_SM_FIFO_STATE ... PIO_SM_GET_DMACTRL:
        if (sm >= RP1_PIO_NUM_SMS) {
            *rc = -FW_EINVAL;
            return true;
        }
        break;
    }

    switch (op) {
    case PIO_CAN_ADD_PROGRAM:
        /* piolib takes any positive number for a yes */
        *rc = firmware_find_space(s, arg16(r, 0), arg16(r, 2)) >= 0;
        break;
    case PIO_ADD_PROGRAM:
        *rc = firmware_add_program(s, r);
        break;
    case PIO_REMOVE_PROGRAM:
        *rc = firmware_remove_program(s, r);
        break;
    case PIO_CLEAR_INSTR_MEM:
        s->used_instrs = 0;
        for (n = 0; n < RP1_PIO_NUM_INSTRS; n++) {
            rp1_pio_write(s->pio, RP1_PIO_INSTR_MEM(n), JMP(n));
        }
        break;
    case PIO_SM_CLAIM:
        *rc = firmware_claim(s, mask);
        break;
    case PIO_SM_UNCLAIM:
        s->claimed_sms &= ~mask;
        break;
    case PIO_SM_IS_CLAIMED:
        *rc = (s->claimed_sms & mask) == mask;
        break;
    case PIO_SM_INIT:
        firmware_sm_init(s, sm, r);
        break;
    case PIO_SM_SET_CONFIG:
        firmware_set_config(s, sm, r);
        break;
    case PIO_SM_EXEC:
        *rc = firmware_exec(s, sm, r);
        break;
    case PIO_SM_CLEAR_FIFOS:
        firmware_clear_fifos(s, sm);
        break;
    case PIO_SM_SET_CLKDIV:
        sm_write(s, sm, RP1_PIO_SM_CLKDIV, arg16(r, 2) << 16 | r->data[4] << 8);
        break;
    case PIO_SM_SET_PINS:
    case PIO_SM_SET_PINDIRS:
        firmware_set_latch(s, sm, arg32(r, 4), arg32(r, 8),
                           op == PIO_SM_SET_PINDIRS);
        break;
    case PIO_SM_SET_ENABLED:
        firmware_set_enabled(s, mask, r->data[2], 0);
        break;
    case PIO_SM_RESTART:
        firmware_set_enabled(s, 0, false, mask * RP1_PIO_CTRL_RESTART(0));
        break;
    case PIO_SM_CLKDIV_RESTART:
        firmware_set_enabled(s, 0, false,
                             mask * RP1_PIO_CTRL_CLKDIV_RESTART(0));
        break;
    case PIO_SM_ENABLE_SYNC:
        firmware_set_enabled(s, mask, true,
                             mask * RP1_PIO_CTRL_CLKDIV_RESTART(0));
        break;
    case PIO_SM_PUT:
        *rc = firmware_put(s, sm, r);
        break;
    case PIO_SM_GET:
        *rc = firmware_get(s, sm, r);
        break;
    case PIO_SM_SET_DMACTRL:
        sm_write(s, sm, arg16(r, 2) & 0xff ? RP1_PIO_SM_DMACTRL_TX
                                           : RP1_PIO_SM_DMACTRL_RX,
                 arg32(r, 4));
        break;
    case PIO_SM_GET_DMACTRL:
        reply32(r, 0);
        reply32(r, sm_read(s, sm, arg16(r, 2) & 0xff ? RP1_PIO_SM_DMACTRL_TX
                                                     : RP1_PIO_SM_DMACTRL_RX));
        break;
    case PIO_GPIO_INIT ... PIO_GPIO_SET_DRIVE_STRENGTH:
        *rc = firmware_gpio(s, op, r);
        break;
    case PIO_READ_HW:
        *rc = firmware_read_hw(s, r);
        break;
    case PIO_WRITE_HW:
        *rc = firmware_write_hw(s, r);
        break;
    case PIO_SM_FIFO_STATE:
        firmware_fifo_state(s, sm, r);
        break;
    case PIO_SM_DRAIN_TX:
        firmware_drain_tx(s, sm);
        break;
    case PIO_SM_GET_FLAGS:
        return firmware_get_flags(s, sm, r);
    case PIO_SET_IRQN_SOURCE_MASK_ENABLED:
        n = arg16(r, 0);
        if (n >= RP1_PIO_NUM_IRQS) {
            *rc = -FW_EINVAL;
            break;
        }
        inte = rp1_pio_read(s->pio, RP1_PIO_INTE(n));
        rp1_pio_write(s->pio, RP1_PIO_INTE(n), r->data[2]
                      ? inte | arg32(r, 4) : inte & ~arg32(r, 4));
        break;
    case PIO_INTERRUPT_GET:
        reply32(r, 0);
        r->reply[r->reply_len++] =
            rp1_pio_read(s->pio, RP1_PIO_IRQ) >> (arg16(r, 0) % 8) & 1;
        break;
    case PIO_INTERRUPT_CLEAR:
        rp1_pio_write(s->pio, RP1_PIO_IRQ, BIT(arg16(r, 0) % 8));
        break;
    default:
        *rc = -FW_EOPNOTSUPP;
        break;
    }
    return true;
}

static void firmware_update_irq(RP1FirmwareState *s)
{
    qemu_set_irq(s->irq, !!(s->host_events & s->host_event_irq_en));
}

/* Answer the request in the SRAM */
static void firmware_answer(void *opaque)
{
    RP1FirmwareState *s = opaque;
    hwaddr base = memory_region_size(s->sram) - RP1_FIRMWARE_SHMEM_SIZE;
    uint8_t *shmem = (uint8_t *)memory_region_get_ram_ptr(s->sram) + base;
    uint32_t head = ldl_le_p(shmem);
    unsigned op = head >> 16;
    Request r = { .len = head & 0xffff };
    int rc = 0;

    if (r.len > sizeof(r.data)) {
        rc = -FW_EINVAL;
    } else {
        /* What the request lacks reads as 0 */
        memcpy(r.data, shmem + 4, r.len);
        if (op == GET_FIRMWARE_VERSION) {
            for (int i = 0; i < 5; i++) {
                reply32(&r, 0);
            }
        } else if (op == GET_FEATURE) {
            bool pio = arg32(&r, 0) == FEATURE_PIO;

            reply32(&r, pio ? PIO_BASE : 0);
            reply32(&r, pio ? PIO_NUM_OPS : 0);
        } else if (op >= PIO_BASE && op < PIO_BASE + PIO_NUM_OPS) {
            if (!firmware_pio(s, op - PIO_BASE, &r, &rc)) {
                timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                    FLAGS_POLL_NS);
                return;
            }
        } else {
            rc = -FW_EOPNOTSUPP;
        }
    }
    trace_rp1_firmware(op, r.len, rc, r.reply_len);

    if (rc < 0) {
        stl_le_p(shmem, rc);
    } else {
        if (!r.reply_len) {
            reply32(&r, rc);
        }
        memcpy(shmem + 4, r.reply, r.reply_len);
        stl_le_p(shmem, r.reply_len);
    }
    memory_region_set_dirty(s->sram, base, RP1_FIRMWARE_SHMEM_SIZE);

    s->proc_events &= ~EVENT_FIRMWARE;
    s->host_events |= EVENT_FIRMWARE;
    firmware_update_irq(s);
}

static uint64_t syscfg_read(void *opaque, hwaddr offset, unsigned size)
{
    RP1FirmwareState *s = RP1_FIRMWARE(opaque);

    switch (rp1_atomic_reg(offset)) {
    case PROC_EVENTS:
        return s->proc_events;
    case HOST_EVENTS:
        return s->host_events;
    case HOST_EVENT_IRQ_EN:
        return s->host_event_irq_en;
    case HOST_EVENT_IRQ:
        return s->host_events & s->host_event_irq_en;
    default:
        qemu_log_mask(LOG_UNIMP, "rp1.syscfg: unmodelled register 0x%04"
                      HWADDR_PRIx "\n", offset);
        return 0;
    }
}

static void syscfg_write(void *opaque, hwaddr offset, uint64_t value,
                         unsigned size)
{
    RP1FirmwareState *s = RP1_FIRMWARE(opaque);
    RP1Atomic op = rp1_atomic_op(offset);

    switch (rp1_atomic_reg(offset)) {
    case PROC_EVENTS:
        s->proc_events = rp1_atomic_apply(op, s->proc_events, value);
        if ((s->proc_events & EVENT_FIRMWARE) && !timer_pending(s->timer)) {
            timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                s->latency);
        }
        break;
    case HOST_EVENTS:
        s->host_events = rp1_atomic_apply(op, s->host_events, value);
        break;
    case HOST_EVENT_IRQ_EN:
        s->host_event_irq_en = rp1_atomic_apply(op, s->host_event_irq_en,
                                                value);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "rp1.syscfg: write to unmodelled or "
                      "read-only register 0x%04" HWADDR_PRIx "\n", offset);
        break;
    }
    firmware_update_irq(s);
}

static const MemoryRegionOps syscfg_ops = {
    .read = syscfg_read,
    .write = syscfg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void rp1_firmware_reset_enter(Object *obj, ResetType type)
{
    RP1FirmwareState *s = RP1_FIRMWARE(obj);

    timer_del(s->timer);
    s->proc_events = 0;
    s->host_events = 0;
    s->host_event_irq_en = 0;
    s->used_instrs = 0;
    s->claimed_sms = 0;
    s->flags_until = 0;
}

static void rp1_firmware_reset_hold(Object *obj, ResetType type)
{
    firmware_update_irq(RP1_FIRMWARE(obj));
}

static void rp1_firmware_realize(DeviceState *dev, Error **errp)
{
    RP1FirmwareState *s = RP1_FIRMWARE(dev);

    if (!s->pio || !s->periph || !s->sram) {
        error_setg(errp, "the pio, periph and sram properties must be set");
        return;
    }
    address_space_init(&s->periph_as, s->periph, "rp1-firmware");
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, firmware_answer, s);
}

static void rp1_firmware_init(Object *obj)
{
    RP1FirmwareState *s = RP1_FIRMWARE(obj);

    memory_region_init_io(&s->iomem, obj, &syscfg_ops, s, "rp1.syscfg",
                          SYSCFG_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const Property rp1_firmware_properties[] = {
    DEFINE_PROP_LINK("pio", RP1FirmwareState, pio, TYPE_RP1_PIO, RP1PIOState *),
    DEFINE_PROP_LINK("periph", RP1FirmwareState, periph, TYPE_MEMORY_REGION,
                     MemoryRegion *),
    DEFINE_PROP_LINK("sram", RP1FirmwareState, sram, TYPE_MEMORY_REGION,
                     MemoryRegion *),
    DEFINE_PROP_UINT32("latency", RP1FirmwareState, latency, 10000),
};

static const VMStateDescription vmstate_rp1_firmware = {
    .name = TYPE_RP1_FIRMWARE,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(timer, RP1FirmwareState),
        VMSTATE_UINT32(proc_events, RP1FirmwareState),
        VMSTATE_UINT32(host_events, RP1FirmwareState),
        VMSTATE_UINT32(host_event_irq_en, RP1FirmwareState),
        VMSTATE_UINT32(used_instrs, RP1FirmwareState),
        VMSTATE_UINT32(claimed_sms, RP1FirmwareState),
        VMSTATE_INT64(flags_until, RP1FirmwareState),
        VMSTATE_END_OF_LIST()
    }
};

static void rp1_firmware_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.enter = rp1_firmware_reset_enter;
    rc->phases.hold = rp1_firmware_reset_hold;
    dc->realize = rp1_firmware_realize;
    dc->vmsd = &vmstate_rp1_firmware;
    dc->desc = "Raspberry Pi RP1 firmware's interface";
    dc->user_creatable = false;
    device_class_set_props(dc, rp1_firmware_properties);
}

static const TypeInfo rp1_firmware_types[] = {
    {
        .name           = TYPE_RP1_FIRMWARE,
        .parent         = TYPE_SYS_BUS_DEVICE,
        .instance_size  = sizeof(RP1FirmwareState),
        .instance_init  = rp1_firmware_init,
        .class_init     = rp1_firmware_class_init,
    },
};

DEFINE_TYPES(rp1_firmware_types)
