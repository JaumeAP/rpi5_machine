/*
 * Synopsys DesignWare I2S controller (DW_apb_i2s)
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Up to four data lines each way, each with a stereo pair of FIFOs, on one
 * bit and one word clock. QEMU's audio is at the other end of the lines.
 *
 * The frames go out and come in at the word clock's rate on the virtual
 * clock, some at a time: TICK_NS apart. A frame that finds no data to send,
 * or no room for what it brings, waits for it for a while (MAX_LATE_MS),
 * where the hardware sends silence, or overruns, at once: neither the
 * emulated CPU nor a DMA controller can answer within a FIFO's length.
 *
 * Not modelled: the TDM interface, the gating of the bit clock, and the DMA
 * requests of single channels, whose enables Linux sets along with those of
 * all of them.
 *
 * Sources: the IP's databook is not public. The registers are those of
 * Linux's driver, sound/soc/dwc in raspberrypi/linux rpi-6.18.y, and of the
 * configuration that the RP1 peripherals datasheet gives (section 3.7).
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "hw/audio/designware_i2s.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/registerfields.h"
#include "migration/vmstate.h"
#include "trace.h"

#define DESIGNWARE_I2S_SIZE     0x1000

REG32(IER,                      0x000)
    FIELD(IER, IEN, 0, 1)
    FIELD(IER, INTF_TYPE, 1, 1)
REG32(IRER,                     0x004)
REG32(ITER,                     0x008)
REG32(CER,                      0x00c)
#define ENABLE_WMASK            0x1
REG32(CCR,                      0x010)
    FIELD(CCR, WSS, 3, 2)
#define CCR_WMASK               0x1f
REG32(RXFFR,                    0x014)
REG32(TXFFR,                    0x018)

/* A channel's registers */
#define CH_BASE                 0x020
#define CH_SIZE                 0x040
REG32(LRBR_LTHR,                0x00)
REG32(RRBR_RTHR,                0x04)
REG32(RER,                      0x08)
REG32(TER,                      0x0c)
#define CH_ENABLE               BIT(0)
REG32(RCR,                      0x10)
REG32(TCR,                      0x14)
#define WLEN_MASK               0x7
#define WLEN_32                 5
REG32(ISR,                      0x18)
#define ISR_RXDA                BIT(0)
#define ISR_RXFO                BIT(1)
#define ISR_TXFE                BIT(4)
#define ISR_TXFO                BIT(5)
#define ISR_MASK                (ISR_RXDA | ISR_RXFO | ISR_TXFE | ISR_TXFO)
REG32(IMR,                      0x1c)
REG32(ROR,                      0x20)
REG32(TOR,                      0x24)
REG32(RFCR,                     0x28)
REG32(TFCR,                     0x2c)
REG32(RFF,                      0x30)
REG32(TFF,                      0x34)

REG32(RXDMA,                    0x1c0)
REG32(RRXDMA,                   0x1c4)
REG32(TXDMA,                    0x1c8)
REG32(RTXDMA,                   0x1cc)
REG32(COMP_PARAM_2,             0x1f0)
    FIELD(COMP_PARAM_2, RX_WORDSIZE_0, 0, 3)
    FIELD(COMP_PARAM_2, RX_WORDSIZE_1, 3, 3)
    FIELD(COMP_PARAM_2, RX_WORDSIZE_2, 7, 3)
    FIELD(COMP_PARAM_2, RX_WORDSIZE_3, 10, 3)
REG32(COMP_PARAM_1,             0x1f4)
    FIELD(COMP_PARAM_1, APB_DATA_WIDTH, 0, 2)
    FIELD(COMP_PARAM_1, FIFO_DEPTH, 2, 2)
    FIELD(COMP_PARAM_1, MODE_EN, 4, 1)
    FIELD(COMP_PARAM_1, TRANSMITTER_BLOCK, 5, 1)
    FIELD(COMP_PARAM_1, RECEIVER_BLOCK, 6, 1)
    FIELD(COMP_PARAM_1, RX_CHANNELS, 7, 2)
    FIELD(COMP_PARAM_1, TX_CHANNELS, 9, 2)
    FIELD(COMP_PARAM_1, TX_WORDSIZE_0, 16, 3)
    FIELD(COMP_PARAM_1, TX_WORDSIZE_1, 19, 3)
    FIELD(COMP_PARAM_1, TX_WORDSIZE_2, 22, 3)
    FIELD(COMP_PARAM_1, TX_WORDSIZE_3, 25, 3)
#define APB_DATA_WIDTH_32       2
#define WORDSIZE_32             4
REG32(COMP_VERSION,             0x1f8)
#define COMP_VERSION_1_11A      0x3131312a      /* "111*" */
REG32(COMP_TYPE,                0x1fc)
#define COMP_TYPE_DW_APB_I2S    0x445701a0
REG32(DMACR,                    0x200)
    FIELD(DMACR, DMAEN_RXCH, 0, 4)          /* a bit for each channel */
    FIELD(DMACR, DMAEN_TXCH, 8, 4)
    FIELD(DMACR, DMAEN_RX, 16, 1)
    FIELD(DMACR, DMAEN_TX, 17, 1)
#define DMACR_WMASK             (R_DMACR_DMAEN_RXCH_MASK | \
                                 R_DMACR_DMAEN_TXCH_MASK | \
                                 R_DMACR_DMAEN_RX_MASK | R_DMACR_DMAEN_TX_MASK)

#define TICK_NS                 (1 * SCALE_MS)
#define MAX_LATE_MS             20

/* What QEMU's audio is given and gives: a left and a right sample */
typedef struct DesignWareI2SFrame {
    uint32_t sample[2];
} DesignWareI2SFrame;
/* About two hundred milliseconds of the usual rates */
#define VOICE_FRAMES            8192
/* The highest rate that QEMU's audio takes */
#define VOICE_MAX_RATE          384000

/* TCR's and RCR's word lengths; none is as good as no register at all */
static unsigned dw_i2s_word_bits(uint32_t cr)
{
    static const uint8_t bits[WLEN_MASK + 1] = {
        32, 12, 16, 20, 24, 32, 32, 32
    };

    return bits[cr & WLEN_MASK];
}

/* Whether software has the channel transmit or receive, once clocked */
static bool dw_i2s_tx_enabled(const DesignWareI2SState *s,
                              const DesignWareI2SChannel *c)
{
    return s->ier & s->iter & c->ter & CH_ENABLE;
}

static bool dw_i2s_rx_enabled(const DesignWareI2SState *s,
                              const DesignWareI2SChannel *c)
{
    return s->ier & s->irer & c->rer & CH_ENABLE;
}

/* Whether the channel does so now */
static bool dw_i2s_tx_running(const DesignWareI2SState *s,
                              const DesignWareI2SChannel *c)
{
    return s->rate && dw_i2s_tx_enabled(s, c);
}

static bool dw_i2s_rx_running(const DesignWareI2SState *s,
                              const DesignWareI2SChannel *c)
{
    return s->rate && dw_i2s_rx_enabled(s, c);
}

/* Whether it does so at a rate that QEMU's audio takes: others are silent */
static bool dw_i2s_plays(const DesignWareI2SState *s,
                         const DesignWareI2SChannel *c)
{
    return dw_i2s_tx_running(s, c) && s->rate <= VOICE_MAX_RATE;
}

static bool dw_i2s_records(const DesignWareI2SState *s,
                           const DesignWareI2SChannel *c)
{
    return dw_i2s_rx_running(s, c) && s->rate <= VOICE_MAX_RATE;
}

/* The word clock's rate in Hz, 0 if it is stopped */
static uint32_t dw_i2s_frame_rate(const DesignWareI2SState *s)
{
    static const uint8_t word_clocks[] = { 16, 24, 32, 32 };
    uint64_t period = clock_get(s->i2sclk);
    unsigned bits = 2 * word_clocks[FIELD_EX32(s->ccr, CCR, WSS)];

    if (!s->producer) {
        return s->sample_rate;
    }
    /* Under a hertz, or so fast that no FIFO could follow */
    if (!s->cer || period > CLOCK_PERIOD_1SEC / bits ||
        period < CLOCK_PERIOD_1SEC / UINT32_MAX) {
        return 0;
    }
    period *= bits;
    return (CLOCK_PERIOD_1SEC + period / 2) / period;
}

static uint32_t dw_i2s_max_late(const DesignWareI2SState *s)
{
    return MIN(MAX(s->rate / (1000 / MAX_LATE_MS), 1), VOICE_FRAMES);
}

/* The backend is ready to play @avail bytes */
static void dw_i2s_play(void *opaque, int avail)
{
    DesignWareI2SChannel *c = opaque;
    DesignWareI2SState *s = c->i2s;

    while (avail >= sizeof(DesignWareI2SFrame) &&
           !fifo8_is_empty(&c->playing)) {
        uint32_t size = MIN(avail, fifo8_num_used(&c->playing));
        const uint8_t *buf;
        size_t written;

        size = QEMU_ALIGN_DOWN(size, sizeof(DesignWareI2SFrame));
        buf = fifo8_peek_bufptr(&c->playing, size, &size);
        written = audio_be_write(s->audio_be, c->out, (void *)buf, size);
        fifo8_drop(&c->playing, written);
        if (written < size) {
            return;
        }
        avail -= written;
    }
    if (fifo8_is_empty(&c->playing) && !dw_i2s_plays(s, c)) {
        audio_be_set_active_out(s->audio_be, c->out, false);
    }
}

/* What the backend records is read as the frames that take it come */
static void dw_i2s_record(void *opaque, int avail)
{
}

/*
 * Have the backend play the channels that are on, and record for them. It is
 * looked for when software first uses one, so that a machine whose software
 * does not has no use for the host's sound. A voice that fails to open is
 * tried again only at another rate, or when the channel is next used, as the
 * backend reports each failure.
 */
static void dw_i2s_update_voices(DesignWareI2SState *s)
{
    struct audsettings as = {
        .freq = s->rate,
        .nchannels = 2,
        .fmt = AUDIO_FORMAT_S32,
        .big_endian = HOST_BIG_ENDIAN,
    };

    for (int i = 0; i < s->num_channels; i++) {
        DesignWareI2SChannel *c = &s->ch[i];
        bool tx = dw_i2s_plays(s, c);
        bool rx = dw_i2s_records(s, c);

        if (!tx && !c->out) {
            c->out_rate = 0;
        }
        if (!rx && !c->in) {
            c->in_rate = 0;
        }
        if ((tx || rx) && !s->audio_be) {
            s->audio_be = audio_get_default_audio_be(NULL);
        }
        if (!s->audio_be) {
            return;
        }
        if (tx && c->out_rate != s->rate) {
            c->out = audio_be_open_out(s->audio_be, c->out,
                                       TYPE_DESIGNWARE_I2S ".out", c,
                                       dw_i2s_play, &as);
            c->out_rate = s->rate;
        }
        if (rx && c->in_rate != s->rate) {
            c->in = audio_be_open_in(s->audio_be, c->in,
                                     TYPE_DESIGNWARE_I2S ".in", c,
                                     dw_i2s_record, &as);
            c->in_rate = s->rate;
        }
        /* One that stops has yet to play the rest: dw_i2s_play() ends it */
        if (tx) {
            audio_be_set_active_out(s->audio_be, c->out, true);
        }
        audio_be_set_active_in(s->audio_be, c->in, rx);
    }
}

/*
 * Move @pos, the place in the round of the channels that the next access to
 * TXDMA or RXDMA is for, on to a channel that is enabled; false if none is
 */
static bool dw_i2s_dma_seek(const DesignWareI2SState *s, uint32_t *pos, bool tx)
{
    for (int i = 0; i < s->num_channels; i++) {
        const DesignWareI2SChannel *c = &s->ch[*pos / 2];

        if ((tx ? c->ter : c->rer) & CH_ENABLE) {
            return true;
        }
        *pos = (*pos / 2 + 1) % s->num_channels * 2;
    }
    return false;
}

static uint32_t dw_i2s_isr(DesignWareI2SChannel *c)
{
    uint32_t isr = c->overruns;

    if (fifo32_num_used(&c->rx[1]) > c->rfcr) {
        isr |= ISR_RXDA;
    }
    if (fifo32_num_used(&c->tx[1]) <= c->tfcr) {
        isr |= ISR_TXFE;
    }
    return isr;
}

/*
 * Drive the interrupt and the DMA requests, which follow the FIFOs' levels.
 * Those of all the channels follow each other, so the next one's to be used
 * tells about the rest.
 */
static void dw_i2s_update_lines(DesignWareI2SState *s)
{
    bool level = false, burst = false, single = false;

    for (int i = 0; i < s->num_channels; i++) {
        level |= dw_i2s_isr(&s->ch[i]) & ~s->ch[i].imr;
    }
    qemu_set_irq(s->irq, s->ier && level);

    if (s->ier && FIELD_EX32(s->dmacr, DMACR, DMAEN_TX) &&
        dw_i2s_dma_seek(s, &s->txdma_pos, true)) {
        DesignWareI2SChannel *c = &s->ch[s->txdma_pos / 2];
        Fifo32 *fifo = &c->tx[s->txdma_pos % 2];

        burst = fifo32_num_used(fifo) <= c->tfcr;
        single = !fifo32_is_full(fifo);
    }
    dw_dma_set_req(s->dma_tx, burst, single);

    burst = single = false;
    if (s->ier && FIELD_EX32(s->dmacr, DMACR, DMAEN_RX) &&
        dw_i2s_dma_seek(s, &s->rxdma_pos, false)) {
        DesignWareI2SChannel *c = &s->ch[s->rxdma_pos / 2];
        Fifo32 *fifo = &c->rx[s->rxdma_pos % 2];

        burst = fifo32_num_used(fifo) > c->rfcr;
        single = !fifo32_is_empty(fifo);
    }
    dw_dma_set_req(s->dma_rx, burst, single);
}

/* Send the frames that are due, as far as there is data */
static void dw_i2s_transmit(DesignWareI2SState *s, DesignWareI2SChannel *c)
{
    unsigned shift = 32 - dw_i2s_word_bits(c->tcr);

    while (c->tx_due && !fifo32_is_empty(&c->tx[0]) &&
           !fifo32_is_empty(&c->tx[1])) {
        DesignWareI2SFrame frame;

        frame.sample[0] = fifo32_pop(&c->tx[0]) << shift;
        frame.sample[1] = fifo32_pop(&c->tx[1]) << shift;
        c->tx_due--;
        trace_designware_i2s_transmit(c - s->ch, frame.sample[0],
                                      frame.sample[1]);
        /* The clocks of the backend and of the machine can drift apart */
        if (c->out && dw_i2s_plays(s, c) &&
            fifo8_num_free(&c->playing) >= sizeof(frame)) {
            fifo8_push_all(&c->playing, (uint8_t *)&frame, sizeof(frame));
        }
    }
}

/* Bring the frames that are late into the FIFOs, as far as there is room */
static void dw_i2s_receive(DesignWareI2SState *s, DesignWareI2SChannel *c)
{
    unsigned shift = 32 - dw_i2s_word_bits(c->rcr);

    while (!fifo8_is_empty(&c->recorded) && !fifo32_is_full(&c->rx[0]) &&
           !fifo32_is_full(&c->rx[1])) {
        DesignWareI2SFrame frame;

        fifo8_pop_buf(&c->recorded, (uint8_t *)&frame, sizeof(frame));
        fifo32_push(&c->rx[0], frame.sample[0] >> shift);
        fifo32_push(&c->rx[1], frame.sample[1] >> shift);
        trace_designware_i2s_receive(c - s->ch, frame.sample[0],
                                     frame.sample[1]);
    }
}

/* Take @frames frames from the backend, and silence for those it lacks */
static void dw_i2s_take_recorded(DesignWareI2SState *s, DesignWareI2SChannel *c,
                                 uint32_t frames)
{
    uint32_t late = fifo8_num_used(&c->recorded) / sizeof(DesignWareI2SFrame);
    uint32_t max_late = dw_i2s_max_late(s);

    if (late + frames > max_late) {
        c->overruns |= ISR_RXFO;
        frames = max_late - MIN(late, max_late);
    }
    while (frames) {
        DesignWareI2SFrame buf[64] = {};
        size_t n = MIN(frames, ARRAY_SIZE(buf));

        if (c->in && dw_i2s_records(s, c)) {
            audio_be_read(s->audio_be, c->in, buf, n * sizeof(buf[0]));
        }
        fifo8_push_all(&c->recorded, (uint8_t *)buf, n * sizeof(buf[0]));
        frames -= n;
    }
}

static void dw_i2s_tick(void *opaque)
{
    DesignWareI2SState *s = DESIGNWARE_I2S(opaque);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t frames = muldiv64(now - s->start_ns, s->rate,
                               NANOSECONDS_PER_SECOND);
    /* More than can wait is lost in any case */
    uint32_t due = MIN(frames - s->frames, dw_i2s_max_late(s) + 1);

    s->frames = frames;
    for (int i = 0; i < s->num_channels; i++) {
        DesignWareI2SChannel *c = &s->ch[i];

        if (dw_i2s_tx_running(s, c)) {
            c->tx_due = MIN(c->tx_due + due, dw_i2s_max_late(s));
            dw_i2s_transmit(s, c);
        }
        if (dw_i2s_rx_running(s, c)) {
            dw_i2s_take_recorded(s, c, due);
            dw_i2s_receive(s, c);
        }
    }
    timer_mod(&s->timer, now + TICK_NS);
    dw_i2s_update_lines(s);
}

/* Start, stop or pace the frames after a change of what decides about them */
static void dw_i2s_update(DesignWareI2SState *s)
{
    bool enabled = false;
    uint32_t rate;

    for (int i = 0; i < s->num_channels; i++) {
        enabled |= dw_i2s_tx_enabled(s, &s->ch[i]) ||
                   dw_i2s_rx_enabled(s, &s->ch[i]);
    }
    rate = enabled ? dw_i2s_frame_rate(s) : 0;
    if (rate != s->rate) {
        trace_designware_i2s_rate(rate);
        s->rate = rate;
        s->frames = 0;
        s->start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        if (rate) {
            timer_mod(&s->timer, s->start_ns + TICK_NS);
        } else {
            timer_del(&s->timer);
        }
    }
    for (int i = 0; i < s->num_channels; i++) {
        DesignWareI2SChannel *c = &s->ch[i];

        /* No frame of before a stop is late after it */
        if (!dw_i2s_tx_running(s, c)) {
            c->tx_due = 0;
        }
        if (!dw_i2s_rx_running(s, c)) {
            fifo8_reset(&c->recorded);
        }
    }
    dw_i2s_update_voices(s);
}

static void dw_i2s_clock_update(void *opaque, ClockEvent event)
{
    dw_i2s_update(DESIGNWARE_I2S(opaque));
}

static void dw_i2s_flush_tx(DesignWareI2SChannel *c)
{
    fifo32_reset(&c->tx[0]);
    fifo32_reset(&c->tx[1]);
}

static void dw_i2s_flush_rx(DesignWareI2SChannel *c)
{
    fifo32_reset(&c->rx[0]);
    fifo32_reset(&c->rx[1]);
}

/* Write a sample to FIFO @side of channel @c */
static void dw_i2s_push(DesignWareI2SState *s, DesignWareI2SChannel *c,
                        unsigned side, uint32_t value)
{
    if (fifo32_is_full(&c->tx[side])) {
        c->overruns |= ISR_TXFO;
        return;
    }
    fifo32_push(&c->tx[side], value);
    dw_i2s_transmit(s, c);
}

static uint32_t dw_i2s_pop(DesignWareI2SState *s, DesignWareI2SChannel *c,
                           unsigned side)
{
    uint32_t value;

    if (fifo32_is_empty(&c->rx[side])) {
        return 0;
    }
    value = fifo32_pop(&c->rx[side]);
    dw_i2s_receive(s, c);
    return value;
}

static uint32_t dw_i2s_channel_read(DesignWareI2SState *s,
                                    DesignWareI2SChannel *c, hwaddr reg)
{
    uint32_t value = 0;

    switch (reg) {
    case A_LRBR_LTHR:
    case A_RRBR_RTHR:
        value = dw_i2s_pop(s, c, reg == A_RRBR_RTHR);
        break;
    case A_RER:
        value = c->rer;
        break;
    case A_TER:
        value = c->ter;
        break;
    case A_RCR:
        value = c->rcr;
        break;
    case A_TCR:
        value = c->tcr;
        break;
    case A_ISR:
        value = dw_i2s_isr(c);
        break;
    case A_IMR:
        value = c->imr;
        break;
    case A_ROR:
        value = !!(c->overruns & ISR_RXFO);
        c->overruns &= ~ISR_RXFO;
        break;
    case A_TOR:
        value = !!(c->overruns & ISR_TXFO);
        c->overruns &= ~ISR_TXFO;
        break;
    case A_RFCR:
        value = c->rfcr;
        break;
    case A_TFCR:
        value = c->tfcr;
        break;
    case A_RFF:
    case A_TFF:
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: no register 0x%02" HWADDR_PRIx
                      "\n", __func__, reg);
        break;
    }
    return value;
}

static void dw_i2s_channel_write(DesignWareI2SState *s,
                                 DesignWareI2SChannel *c, hwaddr reg,
                                 uint32_t value)
{
    switch (reg) {
    case A_LRBR_LTHR:
    case A_RRBR_RTHR:
        dw_i2s_push(s, c, reg == A_RRBR_RTHR, value);
        break;
    case A_RER:
        c->rer = value & CH_ENABLE;
        dw_i2s_update(s);
        break;
    case A_TER:
        c->ter = value & CH_ENABLE;
        dw_i2s_update(s);
        break;
    case A_RCR:
        c->rcr = value & WLEN_MASK;
        break;
    case A_TCR:
        c->tcr = value & WLEN_MASK;
        break;
    case A_IMR:
        c->imr = value & ISR_MASK;
        break;
    case A_RFCR:
        c->rfcr = value % s->fifo_depth;
        break;
    case A_TFCR:
        c->tfcr = value % s->fifo_depth;
        break;
    case A_RFF:
        if (value & 1) {
            dw_i2s_flush_rx(c);
        }
        break;
    case A_TFF:
        if (value & 1) {
            dw_i2s_flush_tx(c);
        }
        break;
    case A_ISR:
    case A_ROR:
    case A_TOR:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: write to read-only register 0x%02"
                      HWADDR_PRIx "\n", __func__, reg);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: no register 0x%02" HWADDR_PRIx
                      "\n", __func__, reg);
        break;
    }
}

static uint32_t dw_i2s_comp_param_1(const DesignWareI2SState *s)
{
    uint32_t value = 0;

    value = FIELD_DP32(value, COMP_PARAM_1, APB_DATA_WIDTH, APB_DATA_WIDTH_32);
    value = FIELD_DP32(value, COMP_PARAM_1, FIFO_DEPTH,
                       ctz32(s->fifo_depth) - 1);
    value = FIELD_DP32(value, COMP_PARAM_1, MODE_EN, s->producer);
    value = FIELD_DP32(value, COMP_PARAM_1, TRANSMITTER_BLOCK, 1);
    value = FIELD_DP32(value, COMP_PARAM_1, RECEIVER_BLOCK, 1);
    value = FIELD_DP32(value, COMP_PARAM_1, RX_CHANNELS, s->num_channels - 1);
    value = FIELD_DP32(value, COMP_PARAM_1, TX_CHANNELS, s->num_channels - 1);
    value = FIELD_DP32(value, COMP_PARAM_1, TX_WORDSIZE_0, WORDSIZE_32);
    value = FIELD_DP32(value, COMP_PARAM_1, TX_WORDSIZE_1, WORDSIZE_32);
    value = FIELD_DP32(value, COMP_PARAM_1, TX_WORDSIZE_2, WORDSIZE_32);
    value = FIELD_DP32(value, COMP_PARAM_1, TX_WORDSIZE_3, WORDSIZE_32);
    return value;
}

static uint32_t dw_i2s_comp_param_2(void)
{
    uint32_t value = 0;

    value = FIELD_DP32(value, COMP_PARAM_2, RX_WORDSIZE_0, WORDSIZE_32);
    value = FIELD_DP32(value, COMP_PARAM_2, RX_WORDSIZE_1, WORDSIZE_32);
    value = FIELD_DP32(value, COMP_PARAM_2, RX_WORDSIZE_2, WORDSIZE_32);
    value = FIELD_DP32(value, COMP_PARAM_2, RX_WORDSIZE_3, WORDSIZE_32);
    return value;
}

/* Take a sample from RXDMA, or give one to TXDMA: a round of the channels */
static uint32_t dw_i2s_rxdma_read(DesignWareI2SState *s)
{
    uint32_t pos, value;

    if (!dw_i2s_dma_seek(s, &s->rxdma_pos, false)) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: no channel is enabled\n", __func__);
        return 0;
    }
    pos = s->rxdma_pos;
    value = dw_i2s_pop(s, &s->ch[pos / 2], pos % 2);
    s->rxdma_pos = (pos + 1) % (2 * s->num_channels);
    return value;
}

static void dw_i2s_txdma_write(DesignWareI2SState *s, uint32_t value)
{
    uint32_t pos;

    if (!dw_i2s_dma_seek(s, &s->txdma_pos, true)) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: no channel is enabled\n", __func__);
        return;
    }
    pos = s->txdma_pos;
    dw_i2s_push(s, &s->ch[pos / 2], pos % 2, value);
    s->txdma_pos = (pos + 1) % (2 * s->num_channels);
}

/* The channel that has the register at @offset, NULL if none does */
static DesignWareI2SChannel *dw_i2s_channel(DesignWareI2SState *s,
                                            hwaddr offset)
{
    unsigned n = (offset - CH_BASE) / CH_SIZE;

    return offset >= CH_BASE && n < s->num_channels ? &s->ch[n] : NULL;
}

static uint64_t dw_i2s_read(void *opaque, hwaddr offset, unsigned size)
{
    DesignWareI2SState *s = DESIGNWARE_I2S(opaque);
    DesignWareI2SChannel *c = dw_i2s_channel(s, offset);
    uint32_t value = 0;

    if (c) {
        value = dw_i2s_channel_read(s, c, (offset - CH_BASE) % CH_SIZE);
        goto out;
    }

    switch (offset) {
    case A_IER:
        value = s->ier;
        break;
    case A_IRER:
        value = s->irer;
        break;
    case A_ITER:
        value = s->iter;
        break;
    case A_CER:
        value = s->cer;
        break;
    case A_CCR:
        value = s->ccr;
        break;
    case A_RXDMA:
        value = dw_i2s_rxdma_read(s);
        break;
    case A_COMP_PARAM_2:
        value = dw_i2s_comp_param_2();
        break;
    case A_COMP_PARAM_1:
        value = dw_i2s_comp_param_1(s);
        break;
    case A_COMP_VERSION:
        value = COMP_VERSION_1_11A;
        break;
    case A_COMP_TYPE:
        value = COMP_TYPE_DW_APB_I2S;
        break;
    case A_DMACR:
        value = s->dmacr;
        break;
    case A_RXFFR:
    case A_TXFFR:
    case A_RRXDMA:
    case A_TXDMA:
    case A_RTXDMA:
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unmodelled register 0x%03" HWADDR_PRIx
                      "\n", __func__, offset);
        break;
    }

out:
    dw_i2s_update_lines(s);
    trace_designware_i2s_read(offset, value);
    return value;
}

static void dw_i2s_write(void *opaque, hwaddr offset, uint64_t value,
                         unsigned size)
{
    DesignWareI2SState *s = DESIGNWARE_I2S(opaque);
    DesignWareI2SChannel *c = dw_i2s_channel(s, offset);

    trace_designware_i2s_write(offset, value);

    if (c) {
        dw_i2s_channel_write(s, c, (offset - CH_BASE) % CH_SIZE, value);
        dw_i2s_update_lines(s);
        return;
    }

    switch (offset) {
    case A_IER:
        if (FIELD_EX32(value, IER, INTF_TYPE)) {
            qemu_log_mask(LOG_UNIMP, "%s: TDM\n", __func__);
        }
        s->ier = value & R_IER_IEN_MASK;
        if (!s->ier) {
            for (int i = 0; i < s->num_channels; i++) {
                dw_i2s_flush_tx(&s->ch[i]);
                dw_i2s_flush_rx(&s->ch[i]);
            }
        }
        dw_i2s_update(s);
        break;
    case A_IRER:
        s->irer = value & ENABLE_WMASK;
        dw_i2s_update(s);
        break;
    case A_ITER:
        s->iter = value & ENABLE_WMASK;
        dw_i2s_update(s);
        break;
    case A_CER:
        s->cer = value & ENABLE_WMASK;
        dw_i2s_update(s);
        break;
    case A_CCR:
        s->ccr = value & CCR_WMASK;
        dw_i2s_update(s);
        break;
    case A_RXFFR:
        if (value & 1) {
            for (int i = 0; i < s->num_channels; i++) {
                dw_i2s_flush_rx(&s->ch[i]);
            }
        }
        break;
    case A_TXFFR:
        if (value & 1) {
            for (int i = 0; i < s->num_channels; i++) {
                dw_i2s_flush_tx(&s->ch[i]);
            }
        }
        break;
    case A_RRXDMA:
        if (value & 1) {
            s->rxdma_pos = 0;
        }
        break;
    case A_TXDMA:
        dw_i2s_txdma_write(s, value);
        break;
    case A_RTXDMA:
        if (value & 1) {
            s->txdma_pos = 0;
        }
        break;
    case A_DMACR:
        s->dmacr = value & DMACR_WMASK;
        break;
    case A_RXDMA:
    case A_COMP_PARAM_2:
    case A_COMP_PARAM_1:
    case A_COMP_VERSION:
    case A_COMP_TYPE:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: write to read-only register 0x%03"
                      HWADDR_PRIx "\n", __func__, offset);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unmodelled register 0x%03" HWADDR_PRIx
                      "\n", __func__, offset);
        break;
    }
    dw_i2s_update_lines(s);
}

/* A DMA controller moves samples of 16 bits with accesses as wide */
static const MemoryRegionOps dw_i2s_ops = {
    .read = dw_i2s_read,
    .write = dw_i2s_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

/* Unverified (PLAN.md P42): the reset values of the thresholds */
static void dw_i2s_reset_enter(Object *obj, ResetType type)
{
    DesignWareI2SState *s = DESIGNWARE_I2S(obj);

    s->ier = 0;
    s->irer = 0;
    s->iter = 0;
    s->cer = 0;
    s->ccr = 0;
    s->dmacr = 0;
    s->rxdma_pos = 0;
    s->txdma_pos = 0;
    for (int i = 0; i < s->num_channels; i++) {
        DesignWareI2SChannel *c = &s->ch[i];

        dw_i2s_flush_tx(c);
        dw_i2s_flush_rx(c);
        fifo8_reset(&c->playing);
        c->rer = CH_ENABLE;
        c->ter = CH_ENABLE;
        c->rcr = WLEN_32;
        c->tcr = WLEN_32;
        c->imr = ISR_MASK;
        c->overruns = 0;
        c->rfcr = s->fifo_depth / 2 - 1;
        c->tfcr = s->fifo_depth / 2;
    }
    dw_i2s_update(s);
}

static void dw_i2s_reset_hold(Object *obj, ResetType type)
{
    dw_i2s_update_lines(DESIGNWARE_I2S(obj));
}

static void dw_i2s_realize(DeviceState *dev, Error **errp)
{
    DesignWareI2SState *s = DESIGNWARE_I2S(dev);

    if (s->num_channels < 1 || s->num_channels > DESIGNWARE_I2S_MAX_CHANNELS) {
        error_setg(errp, "channels must be from 1 to %d",
                   DESIGNWARE_I2S_MAX_CHANNELS);
        return;
    }
    if (s->fifo_depth < 2 || s->fifo_depth > 16 ||
        !is_power_of_2(s->fifo_depth)) {
        error_setg(errp, "fifo-depth must be 2, 4, 8 or 16");
        return;
    }
    for (int i = 0; i < s->num_channels; i++) {
        DesignWareI2SChannel *c = &s->ch[i];

        c->i2s = s;
        for (int side = 0; side < 2; side++) {
            fifo32_create(&c->tx[side], s->fifo_depth);
            fifo32_create(&c->rx[side], s->fifo_depth);
        }
        fifo8_create(&c->playing, VOICE_FRAMES * sizeof(DesignWareI2SFrame));
        fifo8_create(&c->recorded, VOICE_FRAMES * sizeof(DesignWareI2SFrame));
    }
}

static void dw_i2s_init(Object *obj)
{
    DesignWareI2SState *s = DESIGNWARE_I2S(obj);
    DeviceState *dev = DEVICE(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->mmio, obj, &dw_i2s_ops, s, TYPE_DESIGNWARE_I2S,
                          DESIGNWARE_I2S_SIZE);
    sysbus_init_mmio(sbd, &s->mmio);
    sysbus_init_irq(sbd, &s->irq);
    qdev_init_gpio_out_named(dev, s->dma_tx, "dma-tx", DW_DMA_NUM_REQ_LINES);
    qdev_init_gpio_out_named(dev, s->dma_rx, "dma-rx", DW_DMA_NUM_REQ_LINES);
    s->i2sclk = qdev_init_clock_in(dev, "i2sclk", dw_i2s_clock_update, s,
                                   ClockUpdate);
    timer_init_ns(&s->timer, QEMU_CLOCK_VIRTUAL, dw_i2s_tick, s);
}

static void dw_i2s_finalize(Object *obj)
{
    DesignWareI2SState *s = DESIGNWARE_I2S(obj);

    timer_del(&s->timer);
    for (int i = 0; i < DESIGNWARE_I2S_MAX_CHANNELS; i++) {
        DesignWareI2SChannel *c = &s->ch[i];

        if (s->audio_be) {
            audio_be_close_out(s->audio_be, c->out);
            audio_be_close_in(s->audio_be, c->in);
        }
        for (int side = 0; side < 2; side++) {
            fifo32_destroy(&c->tx[side]);
            fifo32_destroy(&c->rx[side]);
        }
        fifo8_destroy(&c->playing);
        fifo8_destroy(&c->recorded);
    }
}

static bool dw_i2s_post_load(void *opaque, int version_id, Error **errp)
{
    DesignWareI2SState *s = DESIGNWARE_I2S(opaque);

    if (s->rxdma_pos >= 2 * s->num_channels ||
        s->txdma_pos >= 2 * s->num_channels) {
        error_setg(errp, "a DMA register is at a channel that does not exist");
        return false;
    }
    /* The rest is as it was, but this QEMU's voices are not open yet */
    dw_i2s_update_voices(s);
    return true;
}

static const VMStateDescription vmstate_dw_i2s_channel = {
    .name = TYPE_DESIGNWARE_I2S "/channel",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_FIFO32(tx[0], DesignWareI2SChannel),
        VMSTATE_FIFO32(tx[1], DesignWareI2SChannel),
        VMSTATE_FIFO32(rx[0], DesignWareI2SChannel),
        VMSTATE_FIFO32(rx[1], DesignWareI2SChannel),
        VMSTATE_UINT32(rer, DesignWareI2SChannel),
        VMSTATE_UINT32(ter, DesignWareI2SChannel),
        VMSTATE_UINT32(rcr, DesignWareI2SChannel),
        VMSTATE_UINT32(tcr, DesignWareI2SChannel),
        VMSTATE_UINT32(imr, DesignWareI2SChannel),
        VMSTATE_UINT32(overruns, DesignWareI2SChannel),
        VMSTATE_UINT32(rfcr, DesignWareI2SChannel),
        VMSTATE_UINT32(tfcr, DesignWareI2SChannel),
        VMSTATE_UINT32(tx_due, DesignWareI2SChannel),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_dw_i2s = {
    .name = TYPE_DESIGNWARE_I2S,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load_errp = dw_i2s_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_CLOCK(i2sclk, DesignWareI2SState),
        VMSTATE_TIMER(timer, DesignWareI2SState),
        VMSTATE_UINT32(ier, DesignWareI2SState),
        VMSTATE_UINT32(irer, DesignWareI2SState),
        VMSTATE_UINT32(iter, DesignWareI2SState),
        VMSTATE_UINT32(cer, DesignWareI2SState),
        VMSTATE_UINT32(ccr, DesignWareI2SState),
        VMSTATE_UINT32(dmacr, DesignWareI2SState),
        VMSTATE_UINT32(rxdma_pos, DesignWareI2SState),
        VMSTATE_UINT32(txdma_pos, DesignWareI2SState),
        VMSTATE_STRUCT_VARRAY_UINT8(ch, DesignWareI2SState, num_channels, 1,
                                    vmstate_dw_i2s_channel,
                                    DesignWareI2SChannel),
        VMSTATE_UINT32(rate, DesignWareI2SState),
        VMSTATE_INT64(start_ns, DesignWareI2SState),
        VMSTATE_UINT64(frames, DesignWareI2SState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property dw_i2s_properties[] = {
    DEFINE_AUDIO_PROPERTIES(DesignWareI2SState, audio_be),
    DEFINE_PROP_UINT8("channels", DesignWareI2SState, num_channels,
                      DESIGNWARE_I2S_MAX_CHANNELS),
    DEFINE_PROP_UINT8("fifo-depth", DesignWareI2SState, fifo_depth, 16),
    DEFINE_PROP_BOOL("producer", DesignWareI2SState, producer, true),
    DEFINE_PROP_UINT32("sample-rate", DesignWareI2SState, sample_rate, 48000),
};

static void dw_i2s_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.enter = dw_i2s_reset_enter;
    rc->phases.hold = dw_i2s_reset_hold;
    dc->realize = dw_i2s_realize;
    dc->vmsd = &vmstate_dw_i2s;
    dc->desc = "Synopsys DesignWare I2S controller";
    set_bit(DEVICE_CATEGORY_SOUND, dc->categories);
    device_class_set_props(dc, dw_i2s_properties);
}

static const TypeInfo dw_i2s_types[] = {
    {
        .name               = TYPE_DESIGNWARE_I2S,
        .parent             = TYPE_SYS_BUS_DEVICE,
        .instance_size      = sizeof(DesignWareI2SState),
        .instance_init      = dw_i2s_init,
        .instance_finalize  = dw_i2s_finalize,
        .class_init         = dw_i2s_class_init,
    },
};

DEFINE_TYPES(dw_i2s_types)
