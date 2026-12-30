/*
 * Synopsys DesignWare APB Synchronous Serial Interface (DW_apb_ssi)
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A serial master of version 4, configured for frames of up to 32 bits.
 *
 * Sources: the RP2040 datasheet, section 4.10, which describes this IP's
 * v4.01a, and Linux's drivers/spi/spi-dw-core.c.
 *
 * The model has no notion of time: a frame takes none. Software can tell in
 * two cases, where the model takes its reading SR over and over, without
 * using DR, for time that passes:
 *
 * - The hardware deasserts the chip select, and clears BUSY, as the transmit
 *   FIFO runs dry, while software that writes DR in time keeps a transfer
 *   going. The model ends the transfer when SR is read a second time in a
 *   row, as software does that waits for BUSY to clear.
 * - Frames that arrive while the receive FIFO is full are lost. The model
 *   holds them back, as if the software read DR in time, until SR has been
 *   read many times in a row, as by software that sends and ignores what it
 *   receives.
 *
 * Not modelled: EEPROM reads whose data a DMA controller takes, the dual and
 * quad SPI formats, the Microwire control frames, slave operation, and other
 * masters on the bus. The clock's rate, polarity and phase make no difference
 * to a QEMU device.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/registerfields.h"
#include "hw/ssi/dw_apb_ssi.h"
#include "migration/vmstate.h"
#include "trace.h"

REG32(CTRLR0,                   0x00)
    FIELD(CTRLR0, FRF, 4, 2)
    FIELD(CTRLR0, SCPH, 6, 1)
    FIELD(CTRLR0, TMOD, 8, 2)
    FIELD(CTRLR0, SRL, 11, 1)
    FIELD(CTRLR0, DFS_32, 16, 5)
    FIELD(CTRLR0, SPI_FRF, 21, 2)
    FIELD(CTRLR0, SSTE, 24, 1)
/* With frames of up to 32 bits, DFS (bits 3:0) gives way to DFS_32 */
#define CTRLR0_WMASK            0x017ffff0
#define FRF_MICROWIRE           2
enum {
    TMOD_TX_AND_RX,
    TMOD_TX_ONLY,
    TMOD_RX_ONLY,
    TMOD_EEPROM_READ,
};
REG32(CTRLR1,                   0x04)
#define CTRLR1_WMASK            0xffff
REG32(SSIENR,                   0x08)
    FIELD(SSIENR, SSI_EN, 0, 1)
REG32(MWCR,                     0x0c)
#define MWCR_WMASK              0x7
REG32(SER,                      0x10)
REG32(BAUDR,                    0x14)
#define BAUDR_WMASK             0xfffe
REG32(TXFTLR,                   0x18)
REG32(RXFTLR,                   0x1c)
REG32(TXFLR,                    0x20)
REG32(RXFLR,                    0x24)
REG32(SR,                       0x28)
    FIELD(SR, BUSY, 0, 1)
    FIELD(SR, TFNF, 1, 1)
    FIELD(SR, TFE, 2, 1)
    FIELD(SR, RFNE, 3, 1)
    FIELD(SR, RFF, 4, 1)
REG32(IMR,                      0x2c)
#define IMR_RESET               0x3f
REG32(ISR,                      0x30)
REG32(RISR,                     0x34)
    FIELD(INT, TXE, 0, 1)
    FIELD(INT, TXO, 1, 1)
    FIELD(INT, RXU, 2, 1)
    FIELD(INT, RXO, 3, 1)
    FIELD(INT, RXF, 4, 1)
REG32(TXOICR,                   0x38)
REG32(RXOICR,                   0x3c)
REG32(RXUICR,                   0x40)
REG32(MSTICR,                   0x44)
REG32(ICR,                      0x48)
REG32(DMACR,                    0x4c)
    FIELD(DMACR, RDMAE, 0, 1)
    FIELD(DMACR, TDMAE, 1, 1)
#define DMACR_WMASK             0x3
REG32(DMATDLR,                  0x50)
REG32(DMARDLR,                  0x54)
REG32(IDR,                      0x58)
REG32(SSI_VERSION_ID,           0x5c)
REG32(DR0,                      0x60)
REG32(DR35,                     0xec)
REG32(RX_SAMPLE_DLY,            0xf0)
/* The dual and quad formats' registers: storage, the formats have no model */
REG32(SPI_CTRLR0,               0xf4)
#define SPI_CTRLR0_WMASK        0xff07fb3f
REG32(TXD_DRIVE_EDGE,           0xf8)
#define TXD_DRIVE_EDGE_WMASK    0xff

#define DW_APB_SSI_SIZE         0x100

/* Reads of SR in a row that end a transfer, and that let frames be lost */
#define POLLS_END               2
#define POLLS_OVERRUN           16

static uint32_t dw_apb_ssi_risr(DWAPBSSIState *s)
{
    uint32_t risr = s->latched;

    if (s->enabled) {
        risr = FIELD_DP32(risr, INT, TXE,
                          fifo32_num_used(&s->tx_fifo) <= s->txftlr);
        risr = FIELD_DP32(risr, INT, RXF,
                          fifo32_num_used(&s->rx_fifo) > s->rxftlr);
    }
    return risr;
}

/* Drive the interrupt and the DMA requests, which follow the FIFOs' levels */
static void dw_apb_ssi_update(DWAPBSSIState *s)
{
    bool tx = s->enabled && FIELD_EX32(s->dmacr, DMACR, TDMAE);
    bool rx = s->enabled && FIELD_EX32(s->dmacr, DMACR, RDMAE);
    uint32_t tx_used = fifo32_num_used(&s->tx_fifo);
    uint32_t rx_used = fifo32_num_used(&s->rx_fifo);

    qemu_set_irq(s->irq, !!(dw_apb_ssi_risr(s) & s->imr));
    dw_dma_set_req(s->dma_tx, tx && tx_used <= s->dmatdlr,
                   tx && tx_used < s->fifo_depth);
    dw_dma_set_req(s->dma_rx, rx && rx_used > s->dmardlr, rx && rx_used);
}

static void dw_apb_ssi_update_cs(DWAPBSSIState *s)
{
    uint32_t asserted = s->transferring ? s->ser : 0;

    for (unsigned i = 0; i < s->num_cs; i++) {
        qemu_set_irq(s->cs[i], !extract32(asserted, i, 1));
    }
}

static void dw_apb_ssi_set_transferring(DWAPBSSIState *s, bool transferring)
{
    if (s->transferring != transferring) {
        trace_dw_apb_ssi_transfer(s->bus_name, transferring ? s->ser : 0);
        s->transferring = transferring;
        dw_apb_ssi_update_cs(s);
    }
}

/* Whether the FIFO's and the pending receptions' frames can go ahead */
static bool dw_apb_ssi_running(DWAPBSSIState *s)
{
    return s->enabled && s->ser && s->baudr;
}

static bool dw_apb_ssi_frames_pending(DWAPBSSIState *s)
{
    return dw_apb_ssi_running(s) &&
           (s->rx_left || s->control_sent || !fifo32_is_empty(&s->tx_fifo));
}

/*
 * One frame on the bus, most significant bit first. QEMU's devices mostly
 * take bytes, so a frame of several is that many transfers.
 */
static uint32_t dw_apb_ssi_frame(DWAPBSSIState *s, uint32_t tx)
{
    int bits = FIELD_EX32(s->ctrlr0, CTRLR0, DFS_32) + 1;
    int step = bits % 8 ? bits : 8;
    uint32_t rx = 0;

    dw_apb_ssi_set_transferring(s, true);

    if (FIELD_EX32(s->ctrlr0, CTRLR0, SRL)) {
        rx = extract32(tx, 0, bits);
    } else {
        for (int shift = bits - step; shift >= 0; shift -= step) {
            uint32_t in = ssi_transfer(s->bus, extract32(tx, shift, step));

            rx = deposit32(rx, shift, step, in);
        }
    }
    trace_dw_apb_ssi_frame(s->bus_name, bits, tx, rx);

    if (FIELD_EX32(s->ctrlr0, CTRLR0, SSTE) &&
        !FIELD_EX32(s->ctrlr0, CTRLR0, SCPH)) {
        dw_apb_ssi_set_transferring(s, false);
    }
    return rx;
}

static void dw_apb_ssi_receive(DWAPBSSIState *s, uint32_t rx)
{
    if (fifo32_is_full(&s->rx_fifo)) {
        s->latched |= R_INT_RXO_MASK;
    } else {
        fifo32_push(&s->rx_fifo, rx);
    }
}

/* Carry out the frames that can go ahead */
static void dw_apb_ssi_run(DWAPBSSIState *s)
{
    unsigned tmod = FIELD_EX32(s->ctrlr0, CTRLR0, TMOD);

    while (dw_apb_ssi_running(s)) {
        bool room = !fifo32_is_full(&s->rx_fifo) || s->polls >= POLLS_OVERRUN;

        if (s->rx_left) {
            if (!room) {
                break;
            }
            s->rx_left--;
            dw_apb_ssi_receive(s, dw_apb_ssi_frame(s, 0));
            continue;
        }
        if (fifo32_is_empty(&s->tx_fifo) ||
            (tmod == TMOD_TX_AND_RX && !room)) {
            break;
        }

        switch (tmod) {
        case TMOD_TX_AND_RX:
            dw_apb_ssi_receive(s,
                               dw_apb_ssi_frame(s, fifo32_pop(&s->tx_fifo)));
            break;
        case TMOD_TX_ONLY:
            dw_apb_ssi_frame(s, fifo32_pop(&s->tx_fifo));
            break;
        case TMOD_RX_ONLY:
            /* The word only starts the reception */
            fifo32_pop(&s->tx_fifo);
            s->rx_left = s->ctrlr1 + 1;
            break;
        case TMOD_EEPROM_READ:
            dw_apb_ssi_frame(s, fifo32_pop(&s->tx_fifo));
            s->control_sent = true;
            break;
        }
    }
    dw_apb_ssi_update(s);
}

/*
 * The hardware goes on from an EEPROM read's opcode and address to its data
 * as the transmit FIFO runs dry. Software that has begun to look at what it
 * receives is done with writing them.
 */
static void dw_apb_ssi_end_control(DWAPBSSIState *s)
{
    if (s->control_sent && dw_apb_ssi_running(s)) {
        s->control_sent = false;
        s->rx_left = s->ctrlr1 + 1;
        dw_apb_ssi_run(s);
    }
}

static uint32_t dw_apb_ssi_read_dr(DWAPBSSIState *s)
{
    uint32_t value;

    dw_apb_ssi_end_control(s);
    s->polls = 0;
    if (!s->enabled || fifo32_is_empty(&s->rx_fifo)) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: read of an empty receive FIFO\n",
                      __func__);
        if (s->enabled) {
            s->latched |= R_INT_RXU_MASK;
            dw_apb_ssi_update(s);
        }
        return 0;
    }
    value = fifo32_pop(&s->rx_fifo);
    dw_apb_ssi_run(s);
    return value;
}

static void dw_apb_ssi_write_dr(DWAPBSSIState *s, uint32_t value)
{
    s->polls = 0;
    if (!s->enabled) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: write while disabled\n", __func__);
        return;
    }
    if (fifo32_is_full(&s->tx_fifo)) {
        s->latched |= R_INT_TXO_MASK;
    } else {
        fifo32_push(&s->tx_fifo, value);
    }
    dw_apb_ssi_run(s);
}

static uint32_t dw_apb_ssi_read_sr(DWAPBSSIState *s)
{
    uint32_t value = 0;

    if (s->polls < POLLS_OVERRUN) {
        s->polls++;
    }
    if (s->polls >= POLLS_END) {
        dw_apb_ssi_end_control(s);
    }
    if (s->polls >= POLLS_OVERRUN) {
        dw_apb_ssi_run(s);
    }
    if (s->polls >= POLLS_END && !dw_apb_ssi_frames_pending(s)) {
        dw_apb_ssi_set_transferring(s, false);
    }

    value = FIELD_DP32(value, SR, BUSY,
                       s->transferring || dw_apb_ssi_frames_pending(s));
    value = FIELD_DP32(value, SR, TFNF, !fifo32_is_full(&s->tx_fifo));
    value = FIELD_DP32(value, SR, TFE, fifo32_is_empty(&s->tx_fifo));
    value = FIELD_DP32(value, SR, RFNE, !fifo32_is_empty(&s->rx_fifo));
    value = FIELD_DP32(value, SR, RFF, fifo32_is_full(&s->rx_fifo));
    return value;
}

/* The value of an interrupt clear register, which clears @bits by the read */
static uint32_t dw_apb_ssi_clear(DWAPBSSIState *s, uint32_t bits)
{
    bool active = s->latched & bits;

    s->latched &= ~bits;
    dw_apb_ssi_update(s);
    return active;
}

static uint64_t dw_apb_ssi_read(void *opaque, hwaddr offset, unsigned size)
{
    DWAPBSSIState *s = DW_APB_SSI(opaque);
    uint32_t value = 0;

    switch (offset) {
    case A_CTRLR0:
        value = s->ctrlr0;
        break;
    case A_CTRLR1:
        value = s->ctrlr1;
        break;
    case A_SSIENR:
        value = s->enabled;
        break;
    case A_MWCR:
        value = s->mwcr;
        break;
    case A_SER:
        value = s->ser;
        break;
    case A_BAUDR:
        value = s->baudr;
        break;
    case A_TXFTLR:
        value = s->txftlr;
        break;
    case A_RXFTLR:
        value = s->rxftlr;
        break;
    case A_TXFLR:
        value = fifo32_num_used(&s->tx_fifo);
        break;
    case A_RXFLR:
        dw_apb_ssi_end_control(s);
        value = fifo32_num_used(&s->rx_fifo);
        break;
    case A_SR:
        value = dw_apb_ssi_read_sr(s);
        break;
    case A_IMR:
        value = s->imr;
        break;
    case A_ISR:
        dw_apb_ssi_end_control(s);
        value = dw_apb_ssi_risr(s) & s->imr;
        break;
    case A_RISR:
        dw_apb_ssi_end_control(s);
        value = dw_apb_ssi_risr(s);
        break;
    case A_TXOICR:
        value = dw_apb_ssi_clear(s, R_INT_TXO_MASK);
        break;
    case A_RXOICR:
        value = dw_apb_ssi_clear(s, R_INT_RXO_MASK);
        break;
    case A_RXUICR:
        value = dw_apb_ssi_clear(s, R_INT_RXU_MASK);
        break;
    case A_MSTICR:
        break;
    case A_ICR:
        value = dw_apb_ssi_clear(s, UINT32_MAX);
        break;
    case A_DMACR:
        value = s->dmacr;
        break;
    case A_DMATDLR:
        value = s->dmatdlr;
        break;
    case A_DMARDLR:
        value = s->dmardlr;
        break;
    case A_IDR:
        value = s->id;
        break;
    case A_SSI_VERSION_ID:
        value = s->component_version;
        break;
    case A_DR0 ... A_DR35:
        value = dw_apb_ssi_read_dr(s);
        break;
    case A_RX_SAMPLE_DLY:
        value = s->rx_sample_dly;
        break;
    case A_SPI_CTRLR0:
        value = s->spi_ctrlr0;
        break;
    case A_TXD_DRIVE_EDGE:
        value = s->txd_drive_edge;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unmodelled register 0x%02" HWADDR_PRIx
                      "\n", __func__, offset);
        break;
    }

    trace_dw_apb_ssi_read(s->bus_name, offset, value);
    return value;
}

static void dw_apb_ssi_write_ctrlr0(DWAPBSSIState *s, uint32_t value)
{
    s->ctrlr0 = value & CTRLR0_WMASK;
    if (FIELD_EX32(s->ctrlr0, CTRLR0, SPI_FRF)) {
        qemu_log_mask(LOG_UNIMP, "%s: dual and quad SPI\n", __func__);
    }
    if (FIELD_EX32(s->ctrlr0, CTRLR0, FRF) == FRF_MICROWIRE) {
        qemu_log_mask(LOG_UNIMP, "%s: Microwire\n", __func__);
    }
}

static void dw_apb_ssi_enable(DWAPBSSIState *s, bool enable)
{
    s->enabled = enable;
    if (!enable) {
        fifo32_reset(&s->tx_fifo);
        fifo32_reset(&s->rx_fifo);
        s->rx_left = 0;
        s->control_sent = false;
        s->polls = 0;
        dw_apb_ssi_set_transferring(s, false);
    }
    dw_apb_ssi_update(s);
}

static void dw_apb_ssi_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    DWAPBSSIState *s = DW_APB_SSI(opaque);

    trace_dw_apb_ssi_write(s->bus_name, offset, value);

    switch (offset) {
    case A_CTRLR0:
    case A_CTRLR1:
    case A_BAUDR:
        if (s->enabled) {
            qemu_log_mask(LOG_GUEST_ERROR, "%s: write to 0x%02" HWADDR_PRIx
                          " while enabled\n", __func__, offset);
        } else if (offset == A_CTRLR0) {
            dw_apb_ssi_write_ctrlr0(s, value);
        } else if (offset == A_CTRLR1) {
            s->ctrlr1 = value & CTRLR1_WMASK;
        } else {
            s->baudr = value & BAUDR_WMASK;
        }
        break;
    case A_SSIENR:
        dw_apb_ssi_enable(s, FIELD_EX32(value, SSIENR, SSI_EN));
        break;
    case A_MWCR:
        s->mwcr = value & MWCR_WMASK;
        break;
    case A_SER:
        s->ser = extract32(value, 0, s->num_cs);
        if (!s->ser) {
            dw_apb_ssi_set_transferring(s, false);
        }
        dw_apb_ssi_update_cs(s);
        dw_apb_ssi_run(s);
        break;
    case A_TXFTLR:
        /* A level the FIFO cannot reach leaves the old one, for both */
        if (value < s->fifo_depth) {
            s->txftlr = value;
            dw_apb_ssi_update(s);
        }
        break;
    case A_RXFTLR:
        if (value < s->fifo_depth) {
            s->rxftlr = value;
            dw_apb_ssi_update(s);
        }
        break;
    case A_IMR:
        s->imr = value & IMR_RESET;
        dw_apb_ssi_update(s);
        break;
    case A_DMACR:
        s->dmacr = value & DMACR_WMASK;
        dw_apb_ssi_update(s);
        break;
    case A_DMATDLR:
        s->dmatdlr = value % s->fifo_depth;
        dw_apb_ssi_update(s);
        break;
    case A_DMARDLR:
        s->dmardlr = value % s->fifo_depth;
        dw_apb_ssi_update(s);
        break;
    case A_DR0 ... A_DR35:
        dw_apb_ssi_write_dr(s, value);
        break;
    case A_RX_SAMPLE_DLY:
        s->rx_sample_dly = value & 0xff;
        break;
    case A_SPI_CTRLR0:
        s->spi_ctrlr0 = value & SPI_CTRLR0_WMASK;
        break;
    case A_TXD_DRIVE_EDGE:
        s->txd_drive_edge = value & TXD_DRIVE_EDGE_WMASK;
        break;
    case A_TXFLR:
    case A_RXFLR:
    case A_SR:
    case A_ISR:
    case A_RISR:
    case A_TXOICR ... A_ICR:
    case A_IDR:
    case A_SSI_VERSION_ID:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: write to read-only register 0x%02"
                      HWADDR_PRIx "\n", __func__, offset);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unmodelled register 0x%02" HWADDR_PRIx
                      "\n", __func__, offset);
        break;
    }
}

static const MemoryRegionOps dw_apb_ssi_ops = {
    .read = dw_apb_ssi_read,
    .write = dw_apb_ssi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void dw_apb_ssi_reset_enter(Object *obj, ResetType type)
{
    DWAPBSSIState *s = DW_APB_SSI(obj);

    fifo32_reset(&s->tx_fifo);
    fifo32_reset(&s->rx_fifo);
    /* Unverified (PLAN.md P34): the reset values, for the RP1 */
    s->ctrlr0 = 0;
    s->ctrlr1 = 0;
    s->mwcr = 0;
    s->ser = 0;
    s->baudr = 0;
    s->txftlr = 0;
    s->rxftlr = 0;
    s->imr = IMR_RESET;
    s->latched = 0;
    s->dmacr = 0;
    s->dmatdlr = 0;
    s->dmardlr = 0;
    s->rx_sample_dly = 0;
    s->spi_ctrlr0 = 0;
    s->txd_drive_edge = 0;
    s->enabled = false;
    s->transferring = false;
    s->control_sent = false;
    s->rx_left = 0;
    s->polls = 0;
}

static void dw_apb_ssi_reset_hold(Object *obj, ResetType type)
{
    DWAPBSSIState *s = DW_APB_SSI(obj);

    dw_apb_ssi_update_cs(s);
    dw_apb_ssi_update(s);
}

static void dw_apb_ssi_realize(DeviceState *dev, Error **errp)
{
    DWAPBSSIState *s = DW_APB_SSI(dev);

    if (s->fifo_depth < 2 || s->fifo_depth > 256) {
        error_setg(errp, "fifo-depth must be from 2 to 256");
        return;
    }
    if (s->num_cs < 1 || s->num_cs > DW_APB_SSI_MAX_CS) {
        error_setg(errp, "num-cs must be from 1 to %d", DW_APB_SSI_MAX_CS);
        return;
    }
    if (!s->bus_name) {
        s->bus_name = g_strdup("spi");
    }
    fifo32_create(&s->tx_fifo, s->fifo_depth);
    fifo32_create(&s->rx_fifo, s->fifo_depth);
    s->bus = ssi_create_bus(dev, s->bus_name);
    qdev_init_gpio_out_named(dev, s->cs, "cs", s->num_cs);
}

static void dw_apb_ssi_init(Object *obj)
{
    DWAPBSSIState *s = DW_APB_SSI(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->mmio, obj, &dw_apb_ssi_ops, s, TYPE_DW_APB_SSI,
                          DW_APB_SSI_SIZE);
    sysbus_init_mmio(sbd, &s->mmio);
    sysbus_init_irq(sbd, &s->irq);
    qdev_init_gpio_out_named(DEVICE(obj), s->dma_tx, "dma-tx",
                             DW_DMA_NUM_REQ_LINES);
    qdev_init_gpio_out_named(DEVICE(obj), s->dma_rx, "dma-rx",
                             DW_DMA_NUM_REQ_LINES);
}

static void dw_apb_ssi_finalize(Object *obj)
{
    DWAPBSSIState *s = DW_APB_SSI(obj);

    fifo32_destroy(&s->tx_fifo);
    fifo32_destroy(&s->rx_fifo);
}

static const VMStateDescription vmstate_dw_apb_ssi = {
    .name = TYPE_DW_APB_SSI,
    .version_id = 2,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_FIFO32(tx_fifo, DWAPBSSIState),
        VMSTATE_FIFO32(rx_fifo, DWAPBSSIState),
        VMSTATE_UINT32(ctrlr0, DWAPBSSIState),
        VMSTATE_UINT32(ctrlr1, DWAPBSSIState),
        VMSTATE_UINT32(mwcr, DWAPBSSIState),
        VMSTATE_UINT32(ser, DWAPBSSIState),
        VMSTATE_UINT32(baudr, DWAPBSSIState),
        VMSTATE_UINT32(txftlr, DWAPBSSIState),
        VMSTATE_UINT32(rxftlr, DWAPBSSIState),
        VMSTATE_UINT32(imr, DWAPBSSIState),
        VMSTATE_UINT32(latched, DWAPBSSIState),
        VMSTATE_UINT32(dmacr, DWAPBSSIState),
        VMSTATE_UINT32(dmatdlr, DWAPBSSIState),
        VMSTATE_UINT32(dmardlr, DWAPBSSIState),
        VMSTATE_UINT32(rx_sample_dly, DWAPBSSIState),
        VMSTATE_UINT32(spi_ctrlr0, DWAPBSSIState),
        VMSTATE_UINT32(txd_drive_edge, DWAPBSSIState),
        VMSTATE_BOOL(enabled, DWAPBSSIState),
        VMSTATE_BOOL(transferring, DWAPBSSIState),
        VMSTATE_BOOL(control_sent, DWAPBSSIState),
        VMSTATE_UINT32(rx_left, DWAPBSSIState),
        VMSTATE_UINT32(polls, DWAPBSSIState),
        VMSTATE_END_OF_LIST()
    }
};

/* The defaults of "id" and "component-version" are an RP2040's */
static const Property dw_apb_ssi_properties[] = {
    DEFINE_PROP_STRING("bus-name", DWAPBSSIState, bus_name),
    DEFINE_PROP_UINT16("fifo-depth", DWAPBSSIState, fifo_depth, 16),
    DEFINE_PROP_UINT8("num-cs", DWAPBSSIState, num_cs, 1),
    DEFINE_PROP_UINT32("id", DWAPBSSIState, id, 0x51535049),
    DEFINE_PROP_UINT32("component-version", DWAPBSSIState, component_version,
                       0x3430312a),
};

static void dw_apb_ssi_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.enter = dw_apb_ssi_reset_enter;
    rc->phases.hold = dw_apb_ssi_reset_hold;
    dc->realize = dw_apb_ssi_realize;
    dc->vmsd = &vmstate_dw_apb_ssi;
    dc->desc = "Synopsys DesignWare APB SSI";
    device_class_set_props(dc, dw_apb_ssi_properties);
}

static const TypeInfo dw_apb_ssi_types[] = {
    {
        .name               = TYPE_DW_APB_SSI,
        .parent             = TYPE_SYS_BUS_DEVICE,
        .instance_size      = sizeof(DWAPBSSIState),
        .instance_init      = dw_apb_ssi_init,
        .instance_finalize  = dw_apb_ssi_finalize,
        .class_init         = dw_apb_ssi_class_init,
    },
};

DEFINE_TYPES(dw_apb_ssi_types)
