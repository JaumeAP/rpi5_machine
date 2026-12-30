/*
 * Synopsys DesignWare AXI DMA Controller (DW_axi_dmac)
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Each channel moves blocks of data between memory and peripherals: one
 * block from its registers, or a linked list of them from memory. A
 * peripheral paces its transfers with the request lines of its handshake
 * interface. Moving the data takes no time, but for a pause of RUN_PAUSE_NS
 * after ITEMS_PER_RUN items.
 *
 * Differences from the hardware that software can see:
 * - a channel stops at once when software disables it, also one that waits
 *   for a peripheral, for which the hardware needs an abort;
 * - a block can have as many items as CHx_BLOCK_TS has room for, more than
 *   the longest that the IP is synthesized for;
 * - the AXI options (bursts, caches, protection, QoS, which master) change
 *   nothing.
 * Not modelled: the software handshake, peripherals as flow controllers,
 * the reload and shadow register kinds of multi-block transfer, status
 * fetches, channel locks and the errors of the register interface.
 *
 * Sources: the IP's databook is not public. The registers, and what the
 * controller does to a list in memory, are those of Linux's driver,
 * drivers/dma/dw-axi-dmac in raspberrypi/linux rpi-6.18.y.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/registerfields.h"
#include "hw/dma/dw_axi_dmac.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "system/dma.h"
#include "trace.h"

REG32(ID,                       0x00)
REG32(COMPVER,                  0x08)
REG32(CFG,                      0x10)
    FIELD(CFG, DMAC_EN, 0, 1)
    FIELD(CFG, INT_EN, 1, 1)
#define CFG_WMASK               0x3
/* Each group of channels' bits has one of write enables above it */
REG32(CHEN,                     0x18)
    FIELD(CHEN, EN, 0, 8)
    FIELD(CHEN, EN_WE, 8, 8)
    FIELD(CHEN, SUSP, 16, 8)
    FIELD(CHEN, SUSP_WE, 24, 8)
REG32(CHEN_H,                   0x1c)
    FIELD(CHEN_H, ABORT, 0, 8)
    FIELD(CHEN_H, ABORT_WE, 8, 8)
REG32(INTSTATUS,                0x30)
REG32(COMMON_INTCLEAR,          0x38)
REG32(COMMON_INTSTATUS_ENA,     0x40)
REG32(COMMON_INTSIGNAL_ENA,     0x48)
REG32(COMMON_INTSTATUS,         0x50)
REG32(RESET,                    0x58)
    FIELD(RESET, RST, 0, 1)

/* A channel's registers */
#define CH_BASE                 0x100
#define CH_SIZE                 0x100
REG32(CH_SAR,                   0x00)
REG32(CH_SAR_H,                 0x04)
REG32(CH_DAR,                   0x08)
REG32(CH_DAR_H,                 0x0c)
REG32(CH_BLOCK_TS,              0x10)
#define CH_BLOCK_TS_WMASK       0x3fffff
REG32(CH_CTL,                   0x18)
REG32(CH_CTL_H,                 0x1c)
FIELD(CTL, SINC, 4, 1)          /* 1: the address stays */
FIELD(CTL, DINC, 6, 1)
FIELD(CTL, SRC_WIDTH, 8, 3)     /* 1 << n bytes */
FIELD(CTL, DST_WIDTH, 11, 3)
FIELD(CTL, SRC_MSIZE, 14, 4)
FIELD(CTL, DST_MSIZE, 18, 4)
FIELD(CTL, IOC_BLKTFR, 58, 1)
FIELD(CTL, LLI_LAST, 62, 1)
FIELD(CTL, LLI_VALID, 63, 1)
REG32(CH_CFG,                   0x20)
REG32(CH_CFG_H,                 0x24)
FIELD(CH_CFG2, SRC_MULTBLK, 0, 2)
FIELD(CH_CFG2, DST_MULTBLK, 2, 2)
FIELD(CH_CFG2, SRC_PER, 4, 6)
FIELD(CH_CFG2, DST_PER, 11, 6)
FIELD(CH_CFG2, TT_FC, 32, 3)
FIELD(CH_CFG2, HS_SEL_SRC, 35, 1)
FIELD(CH_CFG2, HS_SEL_DST, 36, 1)
FIELD(CH_CFG2, PRIORITY, 47, 5)
enum {
    MULTBLK_CONTIGUOUS,
    MULTBLK_RELOAD,
    MULTBLK_SHADOW,
    MULTBLK_LINKED_LIST,
};
/* TT_FC: which ends are peripherals; above 3, one of them controls the flow */
#define TT_FC_SRC_PER           (BIT(2) | BIT(3) | BIT(4) | BIT(5) | BIT(7))
#define TT_FC_DST_PER           (BIT(1) | BIT(3) | BIT(5) | BIT(6) | BIT(7))
#define TT_FC_MAX_DMAC          3
REG32(CH_LLP,                   0x28)
REG32(CH_LLP_H,                 0x2c)
REG32(CH_STATUS,                0x30)
REG32(CH_STATUS_H,              0x34)
REG32(CH_BLK_TFR_RESUMEREQ,     0x48)
REG32(CH_INTSTATUS_ENA,         0x80)
REG32(CH_INTSTATUS,             0x88)
REG32(CH_INTSIGNAL_ENA,         0x90)
REG32(CH_INTCLEAR,              0x98)

#define INT_BLOCK_TFR           BIT(0)
#define INT_DMA_TFR             BIT(1)
/* Decode errors; the slave error of each is two bits up */
#define INT_SRC_DEC_ERR         BIT(5)
#define INT_DST_DEC_ERR         BIT(6)
#define INT_LLI_RD_DEC_ERR      BIT(9)
#define INT_LLI_WR_DEC_ERR      BIT(10)
#define INT_LLI_INVALID_ERR     BIT(13)
#define INT_SUSPENDED           BIT(29)
#define INT_DISABLED            BIT(30)
#define INT_ABORTED             BIT(31)

/* A linked list's item */
typedef struct QEMU_PACKED DWAXIDMACLLI {
    uint64_t sar;
    uint64_t dar;
    uint32_t block_ts;
    uint32_t block_ts_h;
    uint64_t llp;
    uint64_t ctl;
    uint32_t sstat;
    uint32_t dstat;
    uint64_t status;
    uint64_t reserved;
} DWAXIDMACLLI;
QEMU_BUILD_BUG_ON(sizeof(DWAXIDMACLLI) != 64);
#define LLI_ADDR_MASK           (~(uint64_t)0x3f)

/* Items a channel moves before the choice of the channel is made again */
#define ITEMS_PER_TURN          64
/*
 * Items moved before the rest of QEMU gets its turn, and the pause, on the
 * virtual clock: a list may have no end
 */
#define ITEMS_PER_RUN           8192
#define RUN_PAUSE_NS            1000

static void dw_axi_dmac_update_irq(DWAXIDMACState *s)
{
    bool level = false;

    for (int n = 0; n < s->num_channels; n++) {
        level |= s->ch[n].int_status & s->ch[n].int_signal;
    }
    qemu_set_irq(s->irq, level && FIELD_EX32(s->cfg, CFG, INT_EN));
}

static void dw_axi_dmac_set_status(DWAXIDMACChannel *c, uint32_t bits)
{
    c->int_status |= bits & c->int_ena;
}

/* Have the channels run soon, unless they are doing so already */
static void dw_axi_dmac_kick(DWAXIDMACState *s)
{
    if (!s->running) {
        timer_mod(&s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
}

/* A suspension ends with the transfer: the channel's next one runs */
static void dw_axi_dmac_disable_channel(DWAXIDMACChannel *c)
{
    c->enabled = false;
    c->suspended = false;
}

static void dw_axi_dmac_error(DWAXIDMACState *s, DWAXIDMACChannel *c,
                              uint32_t decode_error, MemTxResult result,
                              uint64_t addr)
{
    trace_dw_axi_dmac_error(c - s->ch, addr, result);
    dw_axi_dmac_set_status(c, result & MEMTX_DECODE_ERROR ? decode_error
                                                          : decode_error << 2);
    dw_axi_dmac_disable_channel(c);
}

static bool dw_axi_dmac_src_is_per(const DWAXIDMACChannel *c)
{
    return TT_FC_SRC_PER & BIT(FIELD_EX64(c->cfg, CH_CFG2, TT_FC));
}

static bool dw_axi_dmac_dst_is_per(const DWAXIDMACChannel *c)
{
    return TT_FC_DST_PER & BIT(FIELD_EX64(c->cfg, CH_CFG2, TT_FC));
}

static bool dw_axi_dmac_is_list(const DWAXIDMACChannel *c)
{
    return FIELD_EX64(c->cfg, CH_CFG2, SRC_MULTBLK) == MULTBLK_LINKED_LIST ||
           FIELD_EX64(c->cfg, CH_CFG2, DST_MULTBLK) == MULTBLK_LINKED_LIST;
}

/* Start on the next block; false if there is none */
static bool dw_axi_dmac_start_block(DWAXIDMACState *s, DWAXIDMACChannel *c)
{
    if (dw_axi_dmac_is_list(c)) {
        DWAXIDMACLLI lli;
        MemTxResult result;

        c->lli = c->llp & LLI_ADDR_MASK;
        result = address_space_read(&s->dma_as, c->lli, MEMTXATTRS_UNSPECIFIED,
                                    &lli, sizeof(lli));
        if (result != MEMTX_OK) {
            dw_axi_dmac_error(s, c, INT_LLI_RD_DEC_ERR, result, c->lli);
            return false;
        }
        c->ctl = le64_to_cpu(lli.ctl);
        if (!FIELD_EX64(c->ctl, CTL, LLI_VALID)) {
            /* The channel stays enabled until software resumes it */
            trace_dw_axi_dmac_invalid(c - s->ch, c->lli);
            dw_axi_dmac_set_status(c, INT_LLI_INVALID_ERR);
            c->stalled = true;
            return false;
        }
        c->sar = le64_to_cpu(lli.sar);
        c->dar = le64_to_cpu(lli.dar);
        c->block_ts = le32_to_cpu(lli.block_ts) & CH_BLOCK_TS_WMASK;
        c->llp = le64_to_cpu(lli.llp);
    }
    c->items_left = c->block_ts + 1;
    c->in_block = true;
    trace_dw_axi_dmac_block(c - s->ch, c->sar, c->dar, c->items_left, c->ctl);
    return true;
}

static void dw_axi_dmac_end_block(DWAXIDMACState *s, DWAXIDMACChannel *c)
{
    bool list = dw_axi_dmac_is_list(c);

    c->in_block = false;
    if (list) {
        /* The item is software's again */
        uint64_t ctl = cpu_to_le64(FIELD_DP64(c->ctl, CTL, LLI_VALID, 0));
        uint64_t status = cpu_to_le64(c->block_ts + 1);
        MemTxResult result;

        result = address_space_write(&s->dma_as,
                                     c->lli + offsetof(DWAXIDMACLLI, status),
                                     MEMTXATTRS_UNSPECIFIED, &status,
                                     sizeof(status));
        result |= address_space_write(&s->dma_as,
                                      c->lli + offsetof(DWAXIDMACLLI, ctl),
                                      MEMTXATTRS_UNSPECIFIED, &ctl,
                                      sizeof(ctl));
        if (result != MEMTX_OK) {
            dw_axi_dmac_error(s, c, INT_LLI_WR_DEC_ERR, result, c->lli);
            return;
        }
    }
    if (!list || FIELD_EX64(c->ctl, CTL, IOC_BLKTFR)) {
        dw_axi_dmac_set_status(c, INT_BLOCK_TFR);
    }
    if (!list || FIELD_EX64(c->ctl, CTL, LLI_LAST)) {
        trace_dw_axi_dmac_done(c - s->ch);
        dw_axi_dmac_disable_channel(c);
        dw_axi_dmac_set_status(c, INT_DMA_TFR);
    }
}

/*
 * Take the right to move an item from or to the peripheral with interface
 * @per: one of the transaction under way, or the first of one that it now
 * requests. False if it requests none.
 */
static bool dw_axi_dmac_take_credit(DWAXIDMACState *s, uint32_t *credit,
                                    unsigned per, unsigned msize,
                                    uint32_t items_left)
{
    uint32_t burst = msize ? 2u << msize : 1;

    if (!*credit) {
        if (items_left >= burst) {
            *credit = extract64(s->burst_req, per, 1) ? burst : 0;
        } else {
            *credit = extract64(s->burst_req | s->single_req, per, 1);
        }
    }
    if (!*credit) {
        return false;
    }
    (*credit)--;
    return true;
}

/*
 * Write an item of @dst_size bytes, or what is left of the block, from the
 * channel's FIFO; false if the channel has to wait or has stopped
 */
static bool dw_axi_dmac_write_item(DWAXIDMACState *s, DWAXIDMACChannel *c,
                                   unsigned src_size, unsigned dst_size)
{
    unsigned size = MIN(dst_size, c->fifo_used);
    uint64_t left = (uint64_t)c->items_left * src_size + c->fifo_used;
    uint8_t item[DW_AXI_DMAC_FIFO_SIZE / 2];
    MemTxResult result;

    if (dw_axi_dmac_dst_is_per(c) &&
        !dw_axi_dmac_take_credit(s, &c->dst_credit,
                                 FIELD_EX64(c->cfg, CH_CFG2, DST_PER),
                                 FIELD_EX64(c->ctl, CTL, DST_MSIZE),
                                 DIV_ROUND_UP(left, dst_size))) {
        return false;
    }
    memcpy(item, c->fifo, size);
    c->fifo_used -= size;
    memmove(c->fifo, c->fifo + size, c->fifo_used);
    result = address_space_write(&s->dma_as, c->dar, MEMTXATTRS_UNSPECIFIED,
                                 item, size);
    if (result != MEMTX_OK) {
        dw_axi_dmac_error(s, c, INT_DST_DEC_ERR, result, c->dar);
    }
    if (!c->enabled) {
        return false;
    }
    if (!FIELD_EX64(c->ctl, CTL, DINC)) {
        c->dar += size;
    }
    return true;
}

/* Read an item of @src_size bytes into the FIFO; false as above */
static bool dw_axi_dmac_read_item(DWAXIDMACState *s, DWAXIDMACChannel *c,
                                  unsigned src_size)
{
    uint8_t item[DW_AXI_DMAC_FIFO_SIZE / 2];
    MemTxResult result;

    if (dw_axi_dmac_src_is_per(c) &&
        !dw_axi_dmac_take_credit(s, &c->src_credit,
                                 FIELD_EX64(c->cfg, CH_CFG2, SRC_PER),
                                 FIELD_EX64(c->ctl, CTL, SRC_MSIZE),
                                 c->items_left)) {
        return false;
    }
    result = address_space_read(&s->dma_as, c->sar, MEMTXATTRS_UNSPECIFIED,
                                item, src_size);
    if (result != MEMTX_OK) {
        dw_axi_dmac_error(s, c, INT_SRC_DEC_ERR, result, c->sar);
    }
    if (!c->enabled) {
        return false;
    }
    memcpy(c->fifo + c->fifo_used, item, src_size);
    c->fifo_used += src_size;
    c->items_left--;
    if (!FIELD_EX64(c->ctl, CTL, SINC)) {
        c->sar += src_size;
    }
    return true;
}

/*
 * Read or write one item; false if the channel has to wait or has stopped.
 * An access can also reset the controller, though not through its own
 * registers: software can point an inbound window of PCIe2 at the root
 * complex's registers, whose PERST# resets the whole RP1. So the accesses
 * use no buffer of the channel's, and look at "enabled" afterwards.
 */
static bool dw_axi_dmac_step(DWAXIDMACState *s, DWAXIDMACChannel *c)
{
    unsigned src_size, dst_size;

    if (!c->in_block && !dw_axi_dmac_start_block(s, c)) {
        return false;
    }
    /* The widths' last value is reserved */
    src_size = 1 << MIN(FIELD_EX64(c->ctl, CTL, SRC_WIDTH), 6);
    dst_size = 1 << MIN(FIELD_EX64(c->ctl, CTL, DST_WIDTH), 6);

    if (c->fifo_used >= dst_size || (!c->items_left && c->fifo_used)) {
        if (!dw_axi_dmac_write_item(s, c, src_size, dst_size)) {
            return false;
        }
    } else if (c->items_left) {
        if (!dw_axi_dmac_read_item(s, c, src_size)) {
            return false;
        }
    }

    if (!c->items_left && !c->fifo_used) {
        dw_axi_dmac_end_block(s, c);
    }
    return true;
}

static bool dw_axi_dmac_can_run(const DWAXIDMACChannel *c)
{
    return c->enabled && !c->suspended && !c->stalled;
}

/* The channel of the highest priority that can run, but for those @waiting */
static DWAXIDMACChannel *dw_axi_dmac_arbitrate(DWAXIDMACState *s,
                                               uint32_t waiting)
{
    DWAXIDMACChannel *best = NULL;

    for (int n = 0; n < s->num_channels; n++) {
        DWAXIDMACChannel *c = &s->ch[n];

        if (dw_axi_dmac_can_run(c) && !(waiting & BIT(n)) &&
            (!best || FIELD_EX64(c->cfg, CH_CFG2, PRIORITY) >
                      FIELD_EX64(best->cfg, CH_CFG2, PRIORITY))) {
            best = c;
        }
    }
    return best;
}

static void dw_axi_dmac_run(void *opaque)
{
    DWAXIDMACState *s = DW_AXI_DMAC(opaque);
    MemReentrancyGuard *guard = &DEVICE(s)->mem_reentrancy_guard;
    DWAXIDMACChannel *c;
    uint32_t waiting = 0;
    int moved = 0;

    if (!FIELD_EX32(s->cfg, CFG, DMAC_EN)) {
        return;
    }

    /* A channel's transfers do not reach the controller's own registers */
    guard->engaged_in_io = true;
    s->running = true;
    while (moved < ITEMS_PER_RUN && (c = dw_axi_dmac_arbitrate(s, waiting))) {
        int items = 0;

        while (items < ITEMS_PER_TURN && c->enabled && dw_axi_dmac_step(s, c)) {
            items++;
        }
        moved += items;
        /* What one channel moves can be what another waits for */
        waiting = items ? 0 : waiting | BIT(c - s->ch);
    }
    s->running = false;
    guard->engaged_in_io = false;

    if (moved >= ITEMS_PER_RUN) {
        timer_mod(&s->timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + RUN_PAUSE_NS);
    }
    dw_axi_dmac_update_irq(s);
}

static void dw_axi_dmac_set_req(DWAXIDMACState *s, uint64_t *reqs, int n,
                                int level)
{
    uint64_t old = *reqs;

    *reqs = deposit64(old, n, 1, !!level);
    if (*reqs & ~old) {
        dw_axi_dmac_kick(s);
    }
}

static void dw_axi_dmac_burst_req(void *opaque, int n, int level)
{
    DWAXIDMACState *s = DW_AXI_DMAC(opaque);

    dw_axi_dmac_set_req(s, &s->burst_req, n, level);
}

static void dw_axi_dmac_single_req(void *opaque, int n, int level)
{
    DWAXIDMACState *s = DW_AXI_DMAC(opaque);

    dw_axi_dmac_set_req(s, &s->single_req, n, level);
}

static void dw_axi_dmac_enable_channel(DWAXIDMACState *s, DWAXIDMACChannel *c)
{
    unsigned src = FIELD_EX64(c->cfg, CH_CFG2, SRC_MULTBLK);
    unsigned dst = FIELD_EX64(c->cfg, CH_CFG2, DST_MULTBLK);

    if (src == MULTBLK_RELOAD || src == MULTBLK_SHADOW ||
        dst == MULTBLK_RELOAD || dst == MULTBLK_SHADOW) {
        qemu_log_mask(LOG_UNIMP, "%s: reloaded and shadow registers\n",
                      __func__);
    }
    if (FIELD_EX64(c->cfg, CH_CFG2, TT_FC) > TT_FC_MAX_DMAC) {
        qemu_log_mask(LOG_UNIMP, "%s: a peripheral as flow controller\n",
                      __func__);
    }
    if ((dw_axi_dmac_src_is_per(c) &&
         FIELD_EX64(c->cfg, CH_CFG2, HS_SEL_SRC)) ||
        (dw_axi_dmac_dst_is_per(c) &&
         FIELD_EX64(c->cfg, CH_CFG2, HS_SEL_DST))) {
        qemu_log_mask(LOG_UNIMP, "%s: software handshake\n", __func__);
    }

    c->enabled = true;
    c->stalled = false;
    c->in_block = false;
    c->items_left = 0;
    c->src_credit = 0;
    c->dst_credit = 0;
    c->fifo_used = 0;
}

static void dw_axi_dmac_write_chen(DWAXIDMACState *s, uint32_t value)
{
    for (int n = 0; n < s->num_channels; n++) {
        DWAXIDMACChannel *c = &s->ch[n];

        if (FIELD_EX32(value, CHEN, EN_WE) & BIT(n)) {
            bool enable = FIELD_EX32(value, CHEN, EN) & BIT(n);

            if (enable && !c->enabled) {
                dw_axi_dmac_enable_channel(s, c);
            } else if (!enable && c->enabled) {
                dw_axi_dmac_disable_channel(c);
                dw_axi_dmac_set_status(c, INT_DISABLED);
            }
        }
        /* Only an enabled channel has something to suspend */
        if (FIELD_EX32(value, CHEN, SUSP_WE) & BIT(n) && c->enabled) {
            c->suspended = FIELD_EX32(value, CHEN, SUSP) & BIT(n);
            if (c->suspended) {
                dw_axi_dmac_set_status(c, INT_SUSPENDED);
            }
        }
        /*
         * Linux reads the position right after it enables the channel: load
         * the first block now, or it sees where the last transfer ended
         */
        if (dw_axi_dmac_can_run(c) && !c->in_block &&
            FIELD_EX32(s->cfg, CFG, DMAC_EN)) {
            dw_axi_dmac_start_block(s, c);
        }
    }
    dw_axi_dmac_kick(s);
}

static void dw_axi_dmac_write_abort(DWAXIDMACState *s, uint32_t value)
{
    uint32_t abort = FIELD_EX32(value, CHEN_H, ABORT) &
                     FIELD_EX32(value, CHEN_H, ABORT_WE);

    for (int n = 0; n < s->num_channels; n++) {
        if (abort & BIT(n) && s->ch[n].enabled) {
            dw_axi_dmac_disable_channel(&s->ch[n]);
            dw_axi_dmac_set_status(&s->ch[n], INT_ABORTED);
        }
    }
}

/*
 * All but the peripherals' requests and CFG, which Linux's driver counts on
 * finding as it left it after a software reset
 */
static void dw_axi_dmac_reset_channels(DWAXIDMACState *s)
{
    memset(s->ch, 0, sizeof(s->ch));
    s->common_int_ena = UINT32_MAX;
    s->common_int_signal = UINT32_MAX;
    /* Unverified (PLAN.md P41): the reset values */
    for (int n = 0; n < DW_AXI_DMAC_MAX_CHANNELS; n++) {
        s->ch[n].int_ena = UINT32_MAX;
        s->ch[n].int_signal = UINT32_MAX;
    }
}

/* The 64-bit register that @reg is a half of, NULL if it is of none */
static uint64_t *dw_axi_dmac_reg64(DWAXIDMACChannel *c, hwaddr reg)
{
    switch (reg & ~(hwaddr)4) {
    case A_CH_SAR:
        return &c->sar;
    case A_CH_DAR:
        return &c->dar;
    case A_CH_CTL:
        return &c->ctl;
    case A_CH_CFG:
        return &c->cfg;
    case A_CH_LLP:
        return &c->llp;
    default:
        return NULL;
    }
}

static uint32_t dw_axi_dmac_channel_read(DWAXIDMACChannel *c, hwaddr reg)
{
    const uint64_t *reg64 = dw_axi_dmac_reg64(c, reg);

    if (reg64) {
        return extract64(*reg64, reg & 4 ? 32 : 0, 32);
    }

    switch (reg) {
    case A_CH_BLOCK_TS:
        return c->block_ts;
    case A_CH_STATUS:
        /* The block's items so far */
        return c->in_block ? c->block_ts + 1 - c->items_left : 0;
    case A_CH_STATUS_H:
        return c->fifo_used;
    case A_CH_INTSTATUS_ENA:
        return c->int_ena;
    case A_CH_INTSTATUS:
        return c->int_status;
    case A_CH_INTSIGNAL_ENA:
        return c->int_signal;
    case A_CH_BLK_TFR_RESUMEREQ:
    case A_CH_INTCLEAR:
        return 0;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unmodelled register 0x%02" HWADDR_PRIx
                      "\n", __func__, reg);
        return 0;
    }
}

static void dw_axi_dmac_channel_write(DWAXIDMACState *s, DWAXIDMACChannel *c,
                                      hwaddr reg, uint32_t value)
{
    uint64_t *reg64 = dw_axi_dmac_reg64(c, reg);

    if ((reg64 || reg == A_CH_BLOCK_TS) && c->enabled) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: write to 0x%02" HWADDR_PRIx
                      " of an enabled channel\n", __func__, reg);
        return;
    }
    if (reg64) {
        *reg64 = deposit64(*reg64, reg & 4 ? 32 : 0, 32, value);
        return;
    }

    switch (reg) {
    case A_CH_BLOCK_TS:
        c->block_ts = value & CH_BLOCK_TS_WMASK;
        break;
    case A_CH_BLK_TFR_RESUMEREQ:
        if (value & 1) {
            c->stalled = false;
            dw_axi_dmac_kick(s);
        }
        break;
    case A_CH_INTSTATUS_ENA:
        c->int_ena = value;
        break;
    case A_CH_INTSIGNAL_ENA:
        c->int_signal = value;
        break;
    case A_CH_INTCLEAR:
        c->int_status &= ~value;
        break;
    case A_CH_STATUS:
    case A_CH_STATUS_H:
    case A_CH_INTSTATUS:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: write to read-only register 0x%02"
                      HWADDR_PRIx "\n", __func__, reg);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unmodelled register 0x%02" HWADDR_PRIx
                      "\n", __func__, reg);
        break;
    }
}

/* The high halves of the common registers, but for the one with the aborts */
static bool dw_axi_dmac_is_reserved(hwaddr offset)
{
    return offset & 4 && offset != A_CHEN_H;
}

static uint64_t dw_axi_dmac_read(void *opaque, hwaddr offset, unsigned size)
{
    DWAXIDMACState *s = DW_AXI_DMAC(opaque);
    uint32_t value = 0;

    if (offset >= CH_BASE) {
        value = dw_axi_dmac_channel_read(&s->ch[offset / CH_SIZE - 1],
                                         offset % CH_SIZE);
        trace_dw_axi_dmac_read(offset, value);
        return value;
    }
    if (dw_axi_dmac_is_reserved(offset)) {
        trace_dw_axi_dmac_read(offset, 0);
        return 0;
    }

    switch (offset) {
    case A_COMPVER:
        value = s->component_version;
        break;
    case A_CFG:
        value = s->cfg;
        break;
    case A_CHEN:
        for (int n = 0; n < s->num_channels; n++) {
            value |= s->ch[n].enabled << (R_CHEN_EN_SHIFT + n) |
                     s->ch[n].suspended << (R_CHEN_SUSP_SHIFT + n);
        }
        break;
    case A_INTSTATUS:
        for (int n = 0; n < s->num_channels; n++) {
            value |= !!(s->ch[n].int_status & s->ch[n].int_signal) << n;
        }
        break;
    case A_COMMON_INTSTATUS_ENA:
        value = s->common_int_ena;
        break;
    case A_COMMON_INTSIGNAL_ENA:
        value = s->common_int_signal;
        break;
    case A_ID:
    case A_CHEN_H:
    case A_COMMON_INTCLEAR:
    case A_COMMON_INTSTATUS:
    case A_RESET:
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unmodelled register 0x%02" HWADDR_PRIx
                      "\n", __func__, offset);
        break;
    }
    trace_dw_axi_dmac_read(offset, value);
    return value;
}

static void dw_axi_dmac_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    DWAXIDMACState *s = DW_AXI_DMAC(opaque);

    trace_dw_axi_dmac_write(offset, value);

    if (offset >= CH_BASE) {
        dw_axi_dmac_channel_write(s, &s->ch[offset / CH_SIZE - 1],
                                  offset % CH_SIZE, value);
        dw_axi_dmac_update_irq(s);
        return;
    }
    if (dw_axi_dmac_is_reserved(offset)) {
        return;
    }

    switch (offset) {
    case A_CFG:
        s->cfg = value & CFG_WMASK;
        dw_axi_dmac_kick(s);
        break;
    case A_CHEN:
        dw_axi_dmac_write_chen(s, value);
        break;
    case A_CHEN_H:
        dw_axi_dmac_write_abort(s, value);
        break;
    case A_COMMON_INTSTATUS_ENA:
        s->common_int_ena = value;
        break;
    case A_COMMON_INTSIGNAL_ENA:
        s->common_int_signal = value;
        break;
    case A_RESET:
        if (FIELD_EX32(value, RESET, RST)) {
            dw_axi_dmac_reset_channels(s);
        }
        break;
    case A_COMMON_INTCLEAR:
        break;
    case A_ID:
    case A_COMPVER:
    case A_INTSTATUS:
    case A_COMMON_INTSTATUS:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: write to read-only register 0x%02"
                      HWADDR_PRIx "\n", __func__, offset);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unmodelled register 0x%02" HWADDR_PRIx
                      "\n", __func__, offset);
        break;
    }
    dw_axi_dmac_update_irq(s);
}

static const MemoryRegionOps dw_axi_dmac_ops = {
    .read = dw_axi_dmac_read,
    .write = dw_axi_dmac_write,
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

/* The requests stay: the peripherals drive them, in their own resets too */
static void dw_axi_dmac_reset_enter(Object *obj, ResetType type)
{
    DWAXIDMACState *s = DW_AXI_DMAC(obj);

    timer_del(&s->timer);
    s->cfg = 0;
    dw_axi_dmac_reset_channels(s);
}

static void dw_axi_dmac_reset_hold(Object *obj, ResetType type)
{
    dw_axi_dmac_update_irq(DW_AXI_DMAC(obj));
}

static void dw_axi_dmac_realize(DeviceState *dev, Error **errp)
{
    DWAXIDMACState *s = DW_AXI_DMAC(dev);

    if (!s->num_channels || s->num_channels > DW_AXI_DMAC_MAX_CHANNELS) {
        error_setg(errp, "num-channels must be from 1 to %d",
                   DW_AXI_DMAC_MAX_CHANNELS);
        return;
    }
    if (!s->dma_mr) {
        error_setg(errp, "the \"dma\" link is not set");
        return;
    }
    address_space_init(&s->dma_as, s->dma_mr, TYPE_DW_AXI_DMAC);
    memory_region_init_io(&s->mmio, OBJECT(s), &dw_axi_dmac_ops, s,
                          TYPE_DW_AXI_DMAC,
                          CH_BASE + s->num_channels * CH_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mmio);
    timer_init_ns(&s->timer, QEMU_CLOCK_VIRTUAL, dw_axi_dmac_run, s);
}

static void dw_axi_dmac_init(Object *obj)
{
    DWAXIDMACState *s = DW_AXI_DMAC(obj);

    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_in_named(DEVICE(obj), dw_axi_dmac_burst_req,
                            DW_AXI_DMAC_BURST_REQ, DW_AXI_DMAC_NUM_REQS);
    qdev_init_gpio_in_named(DEVICE(obj), dw_axi_dmac_single_req,
                            DW_AXI_DMAC_SINGLE_REQ, DW_AXI_DMAC_NUM_REQS);
}

static bool dw_axi_dmac_post_load(void *opaque, int version_id, Error **errp)
{
    DWAXIDMACState *s = DW_AXI_DMAC(opaque);

    for (int n = 0; n < DW_AXI_DMAC_MAX_CHANNELS; n++) {
        /* An item more than the widest that waits has to fit */
        if (s->ch[n].fifo_used > DW_AXI_DMAC_FIFO_SIZE / 2) {
            error_setg(errp, "channel %d has %u bytes in its FIFO", n,
                       s->ch[n].fifo_used);
            return false;
        }
    }
    return true;
}

static const VMStateDescription vmstate_dw_axi_dmac_channel = {
    .name = TYPE_DW_AXI_DMAC "/channel",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(sar, DWAXIDMACChannel),
        VMSTATE_UINT64(dar, DWAXIDMACChannel),
        VMSTATE_UINT64(llp, DWAXIDMACChannel),
        VMSTATE_UINT64(ctl, DWAXIDMACChannel),
        VMSTATE_UINT64(cfg, DWAXIDMACChannel),
        VMSTATE_UINT32(block_ts, DWAXIDMACChannel),
        VMSTATE_UINT32(int_ena, DWAXIDMACChannel),
        VMSTATE_UINT32(int_status, DWAXIDMACChannel),
        VMSTATE_UINT32(int_signal, DWAXIDMACChannel),
        VMSTATE_BOOL(enabled, DWAXIDMACChannel),
        VMSTATE_BOOL(suspended, DWAXIDMACChannel),
        VMSTATE_BOOL(stalled, DWAXIDMACChannel),
        VMSTATE_BOOL(in_block, DWAXIDMACChannel),
        VMSTATE_UINT64(lli, DWAXIDMACChannel),
        VMSTATE_UINT32(items_left, DWAXIDMACChannel),
        VMSTATE_UINT32(src_credit, DWAXIDMACChannel),
        VMSTATE_UINT32(dst_credit, DWAXIDMACChannel),
        VMSTATE_UINT32(fifo_used, DWAXIDMACChannel),
        VMSTATE_UINT8_ARRAY(fifo, DWAXIDMACChannel, DW_AXI_DMAC_FIFO_SIZE),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_dw_axi_dmac = {
    .name = TYPE_DW_AXI_DMAC,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load_errp = dw_axi_dmac_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER(timer, DWAXIDMACState),
        VMSTATE_UINT32(cfg, DWAXIDMACState),
        VMSTATE_UINT32(common_int_ena, DWAXIDMACState),
        VMSTATE_UINT32(common_int_signal, DWAXIDMACState),
        VMSTATE_UINT64(burst_req, DWAXIDMACState),
        VMSTATE_UINT64(single_req, DWAXIDMACState),
        VMSTATE_STRUCT_ARRAY(ch, DWAXIDMACState, DW_AXI_DMAC_MAX_CHANNELS, 1,
                             vmstate_dw_axi_dmac_channel, DWAXIDMACChannel),
        VMSTATE_END_OF_LIST()
    }
};

static const Property dw_axi_dmac_properties[] = {
    DEFINE_PROP_UINT8("num-channels", DWAXIDMACState, num_channels,
                      DW_AXI_DMAC_MAX_CHANNELS),
    DEFINE_PROP_UINT32("component-version", DWAXIDMACState, component_version,
                       0x3130312a),     /* "101*" */
    DEFINE_PROP_LINK("dma", DWAXIDMACState, dma_mr, TYPE_MEMORY_REGION,
                     MemoryRegion *),
};

static void dw_axi_dmac_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.enter = dw_axi_dmac_reset_enter;
    rc->phases.hold = dw_axi_dmac_reset_hold;
    dc->realize = dw_axi_dmac_realize;
    dc->vmsd = &vmstate_dw_axi_dmac;
    dc->desc = "Synopsys DesignWare AXI DMA Controller";
    device_class_set_props(dc, dw_axi_dmac_properties);
}

static const TypeInfo dw_axi_dmac_types[] = {
    {
        .name           = TYPE_DW_AXI_DMAC,
        .parent         = TYPE_SYS_BUS_DEVICE,
        .instance_size  = sizeof(DWAXIDMACState),
        .instance_init  = dw_axi_dmac_init,
        .class_init     = dw_axi_dmac_class_init,
    },
};

DEFINE_TYPES(dw_axi_dmac_types)
