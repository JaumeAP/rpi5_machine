/*
 * Broadcom BCM54210PE Ethernet PHY
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The PHY of the Raspberry Pi CM4 and CM5: the registers Linux's Broadcom
 * driver uses, and the part's IEEE 1588 hardware, which are a clock, the time
 * stamping of the PTP messages that pass and a pin, SYNC_OUT, whose edges the
 * clock times or makes.
 *
 * There is no public datasheet. Sources: "BCM54210PE PTP hardware"
 * (github.com/jclark/bcm54210pe-ptp-re), which says for each field whether it
 * comes from Linux, from Broadcom's SDK or from measurements on boards; "[RE]"
 * below. Linux's drivers/net/phy/bcm-phy-ptp.c and bcm-phy-lib.c
 * (raspberrypi/linux rpi-6.18.y). And satpulse.net's article of 2026-11-29 on
 * the limitations of the PTP support on the CM4 and CM5, "[SP]".
 *
 * The part's own limitations are here, for software to live with:
 * - messages with a minorVersionPTP other than 0 pass without a time stamp;
 * - one heartbeat time stamp serves both to read the clock and to time the
 *   pin's edges: the last framesync wins, and nothing tells them apart;
 * - no interrupt says that there is one;
 * - without a carrier the clock stands still and the pin gives no pulses;
 * - a time stamp written into a message over UDP takes away its checksum,
 *   also over IPv6, where that makes the message invalid;
 * - latencies are not compensated.
 *
 * Unverified (PLAN.md P44): what docs/CM5.md lists as assumptions.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "qapi/qapi-builtin-type-infos.h"
#include "qapi/visitor.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/registerfields.h"
#include "hw/core/timed_irq.h"
#include "hw/net/bcm54210pe.h"
#include "hw/net/ptp_message.h"
#include "migration/vmstate.h"
#include "trace.h"

/* The MDIO registers of Broadcom's PHYs: Linux's include/linux/brcmphy.h */
#define REG_ECR                 0x10
#define ECR_INT_MASK            BIT(12)
#define REG_EXP_DATA            0x15
#define REG_EXP_SEL             0x17
#define REG_AUX_CTL             0x18
#define AUX_CTL_MISC            7
#define AUX_CTL_MISC_WREN       BIT(15)
#define REG_ISR                 0x1a
#define REG_IMR                 0x1b
#define INT_LINK                BIT(1)
#define REG_SHADOW              0x1c
#define SHADOW_WRITE            BIT(15)

/* Expansion registers: [RE], "Register reference" */
#define EXP_SLICE_CTRL          0x810
#define SLICE_TX_EN             BIT(0)
#define SLICE_RX_EN             BIT(8)
#define EXP_TX_EVENT_MODE       0x811
#define EXP_RX_EVENT_MODE       0x819
#define EXP_TX_TS_CAPTURE       0x821
#define EXP_RX_TS_CAPTURE       0x822
#define EXP_TIME_CODE_0         0x854
#define EXP_DPLL_SELECT         0x85b
#define DPLL_HB_SEC_NS          BIT(6)
#define EXP_SHADOW_CTRL         0x85c
#define EXP_SHADOW_LOAD         0x85d
#define LOAD_TIME_CODE          BIT(10)
#define LOAD_SYNC_OUT           BIT(9)
#define LOAD_LOCAL_TIME         BIT(7)
#define LOAD_FREQUENCY          BIT(6)
#define EXP_INTR_STATUS         0x85f
#define INTR_HEARTBEAT          BIT(0)
#define INTR_TX                 BIT(1)
#define EXP_TX_CTL              0x860
#define EXP_RX_CTL              0x861
#define RX_CTL_L2               BIT(1)
#define RX_CTL_UDP4             BIT(2)
#define RX_CTL_UDP6             BIT(3)
#define EXP_NCO_FREQ_LSB        0x873
#define EXP_NCO_FREQ_MSB        0x874
#define EXP_NCO_TIME_0          0x875
#define EXP_NCO_TIME_2_CTRL     0x877
#define NCO_FREQ_MDIO_SEL       BIT(14)
#define EXP_SYNC_OUT_0          0x878
#define EXP_SYNC_IN_DIVIDER     0x87b
#define EXP_SYNOUT_TS_0         0x87c
#define EXP_NSE_CTRL            0x87f
#define NSE_SYNC_OUT_MASK       3
#define NSE_ONE_SHOT            1
#define NSE_SYNC_IN1            BIT(3)
#define NSE_CPU_FRAMESYNC       BIT(5)
#define NSE_INIT                BIT(12)
#define NSE_CAPTURE             BIT(13)
#define EXP_TS_READ_CTRL        0x885
#define TS_READ_START           BIT(0)
#define TS_READ_END             BIT(1)
#define EXP_HB_REG_0            0x886
#define EXP_HB_REG_3            0x8ec
#define EXP_HB_REG_4            0x8ed
#define EXP_TS_REG_0            0x889
#define EXP_TS_REG_3            0x8c4
#define EXP_TS_INFO_0           0x88c
#define EXP_TS_INFO_1           0x88d
#define TS_INFO_1_TX            BIT(11)
#define EXP_HB_STAT_CTRL        0x88e
#define HB_READ_START           BIT(10)
#define HB_READ_END             BIT(11)
#define EXP_TIME_SYNC           0xff5

/* The modes of the event messages, two bits for each message type */
enum {
    MODE_NONE,
    MODE_UPDATE_CORRECTION,
    MODE_COUNT,                 /* of 48 bits of nanoseconds, received only */
    MODE_TIMESTAMP,
};

#define CLOCK_HZ                125000000
#define NOMINAL_INCREMENT       (8ULL << 32)
#define LOCAL_MASK              MAKE_64BIT_MASK(0, 48)
#define INSERTED_LEN            8

static int64_t bcm54210pe_now(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

/* The local time is loaded as a count of nanoseconds and wraps at 2^48 */
static uint64_t bcm54210pe_local(BCM54210PEState *s, int64_t when)
{
    PTPTime t = ptp_clock_get(&s->local, when);

    return (t.sec * NANOSECONDS_PER_SECOND + t.ns) & LOCAL_MASK;
}

static uint64_t bcm54210pe_exp_get(BCM54210PEState *s, unsigned reg, int n)
{
    uint64_t value = 0;

    for (int i = 0; i < n; i++) {
        value |= (uint64_t)s->exp[reg + i] << 16 * i;
    }
    return value;
}

static void bcm54210pe_update_irq(BCM54210PEState *s)
{
    bool pending = (s->regs[REG_ISR] & ~s->regs[REG_IMR]) &&
                   !(s->regs[REG_ECR] & ECR_INT_MASK);

    qemu_set_irq(s->interrupt, !pending);
}

static void bcm54210pe_capture(BCM54210PEState *s, int64_t when)
{
    /* Of two events that got here in the wrong order, the later one stays */
    if (s->heartbeat && when < s->heartbeat_when) {
        return;
    }
    s->heartbeat_time = ptp_clock_get(&s->clock, when);
    s->heartbeat_when = when;
    s->heartbeat = true;
    trace_bcm54210pe_capture(when, s->heartbeat_time.sec,
                             s->heartbeat_time.ns);
}

/* When the output next changes: the end of a pulse, or the start of one */
static void bcm54210pe_schedule(BCM54210PEState *s, int64_t now)
{
    uint64_t ahead;
    PTPTime target;

    /* A pulse whose time has come is on its way, whatever changes now */
    if (!s->out_level && !s->matched) {
        s->edge = INT64_MAX;
        /* A target that has passed comes again when the local time wraps */
        ahead = (s->target - bcm54210pe_local(s, now)) & LOCAL_MASK;
        if (s->armed && s->link) {
            target = ptp_clock_get(&s->local, now);
            ahead += target.ns;
            target.sec += ahead / NANOSECONDS_PER_SECOND;
            target.ns = ahead % NANOSECONDS_PER_SECOND;
            target.frac = 0;
            s->edge = ptp_clock_when(&s->local, target);
            if (s->edge < INT64_MAX - s->sync_out_latency) {
                s->edge += s->sync_out_latency;
            }
        }
    }
    if (s->edge == INT64_MAX) {
        timer_del(s->timer);
    } else {
        timer_mod(s->timer, s->edge);
    }
}

static void bcm54210pe_run(BCM54210PEState *s, int64_t until);

/*
 * The instant at which the clock acts on what software prepared: it captures
 * the time, and loads the groups of shadow registers that are selected.
 */
static void bcm54210pe_framesync(BCM54210PEState *s, int64_t when)
{
    uint16_t nse = s->exp[EXP_NSE_CTRL];
    uint16_t load = s->exp[EXP_SHADOW_LOAD] | s->exp[EXP_SHADOW_CTRL];
    uint64_t ns;

    bcm54210pe_run(s, when);
    if (nse & NSE_CAPTURE) {
        bcm54210pe_capture(s, when);
    }

    if ((load & LOAD_TIME_CODE) && (nse & NSE_INIT)) {
        ptp_clock_set_time(&s->clock, when, (PTPTime) {
            .sec = bcm54210pe_exp_get(s, EXP_TIME_CODE_0 + 2, 3),
            .ns = bcm54210pe_exp_get(s, EXP_TIME_CODE_0, 2),
        });
    }
    if (load & LOAD_LOCAL_TIME) {
        ns = bcm54210pe_exp_get(s, EXP_NCO_TIME_0, 3) << 4 & LOCAL_MASK;
        ptp_clock_set_time(&s->local, when, (PTPTime) {
            .sec = ns / NANOSECONDS_PER_SECOND,
            .ns = ns % NANOSECONDS_PER_SECOND,
        });
    }
    if (load & LOAD_FREQUENCY) {
        s->nco_freq = bcm54210pe_exp_get(s, EXP_NCO_FREQ_LSB, 2);
    }
    /*
     * The bit that selects this frequency is in a register of the local time,
     * and loading that without the bit loses the frequency [RE]
     */
    if (load & (LOAD_FREQUENCY | LOAD_LOCAL_TIME)) {
        /* In units of 2^-28 ns */
        uint64_t inc = s->exp[EXP_NCO_TIME_2_CTRL] & NCO_FREQ_MDIO_SEL
                       ? (uint64_t)s->nco_freq << 4 : NOMINAL_INCREMENT;

        ptp_clock_set_increment(&s->clock, when, inc);
        ptp_clock_set_increment(&s->local, when, inc);
    }
    if (load & LOAD_SYNC_OUT) {
        uint64_t out = bcm54210pe_exp_get(s, EXP_SYNC_OUT_0, 3);

        s->interval = extract64(out, 0, 30);
        s->width = extract64(out, 30, 9);
        s->target = bcm54210pe_exp_get(s, EXP_SYNOUT_TS_0, 3) & ~0xfULL;
    }
    trace_bcm54210pe_framesync(when, nse, load);

    if (nse & NSE_INIT) {
        s->exp[EXP_SHADOW_LOAD] = 0;
    }
    bcm54210pe_schedule(s, when);
}

static void bcm54210pe_set_nse(BCM54210PEState *s, uint16_t value,
                               int64_t when)
{
    uint16_t old = s->exp[EXP_NSE_CTRL];
    unsigned mode = value & NSE_SYNC_OUT_MASK;

    bcm54210pe_run(s, when);
    s->exp[EXP_NSE_CTRL] = value;
    if (value & ~old & NSE_CPU_FRAMESYNC) {
        bcm54210pe_framesync(s, when);
    }

    if (!mode) {
        s->armed = false;
    } else if ((value & NSE_INIT) && mode != (old & NSE_SYNC_OUT_MASK)) {
        s->armed = true;
    }
    if (mode == NSE_SYNC_OUT_MASK) {
        qemu_log_mask(LOG_UNIMP, "bcm54210pe: SYNC_OUT mode 3, a pulse train "
                      "with a one-shot pulse, is a plain pulse train here\n");
    }
    bcm54210pe_schedule(s, when);
}

/* The pin is one node: what drives it from outside, or the PHY's pulses */
static void bcm54210pe_update_pin(BCM54210PEState *s, int64_t when)
{
    bool level = s->ext_level || s->out_level;
    uint16_t divider = s->exp[EXP_SYNC_IN_DIVIDER];

    if (level == s->pin_level) {
        return;
    }
    s->pin_level = level;
    trace_bcm54210pe_pin(when, level);
    timed_irq_set(s->sync_out, level, when);
    notifier_list_notify(&s->watchers, &(TimedEdge) {
        .level = level,
        .when = when,
    });

    /* SYNC_IN1 is on it too, and takes the rising edges */
    if (level && (s->exp[EXP_NSE_CTRL] & NSE_SYNC_IN1) &&
        ++s->sync_in_edges >= divider) {
        s->sync_in_edges = 0;
        bcm54210pe_framesync(s, when + s->sync_in_latency);
    }
}

/* The clock has come to the target: on to the next one */
static void bcm54210pe_match(BCM54210PEState *s)
{
    s->matched = true;
    if ((s->exp[EXP_NSE_CTRL] & NSE_SYNC_OUT_MASK) == NSE_ONE_SHOT ||
        !s->interval) {
        s->armed = false;
    } else {
        s->target += (uint64_t)s->interval * 8;
    }
}

/*
 * Change the output as it should have by @until: before anything that depends
 * on it, as the timer may be late
 */
static void bcm54210pe_run(BCM54210PEState *s, int64_t until)
{
    while (s->edge <= until) {
        int64_t when = s->edge;

        if (!s->out_level && !s->matched) {
            bcm54210pe_match(s);
        }
        s->matched = false;
        s->out_level = !s->out_level;
        if (s->out_level) {
            s->edge = when + s->width * 8;
        }
        bcm54210pe_update_pin(s, when);
        bcm54210pe_schedule(s, when);
    }
    if (!s->out_level && !s->matched && s->edge != INT64_MAX &&
        s->edge - s->sync_out_latency <= until) {
        bcm54210pe_match(s);
    }
}

static void bcm54210pe_tick(void *opaque)
{
    bcm54210pe_run(opaque, bcm54210pe_now());
}

static void bcm54210pe_set_sync(void *opaque, int n, int level)
{
    BCM54210PEState *s = BCM54210PE(opaque);

    s->ext_level = level > 0;
    bcm54210pe_update_pin(s, timed_irq_when());
}

TimedPin bcm54210pe_get_sync_pin(BCM54210PEState *s)
{
    return (TimedPin) {
        .watchers = &s->watchers,
        .drive = qdev_get_gpio_in_named(DEVICE(s), "sync", 0),
        .level = s->pin_level,
    };
}

static uint16_t bcm54210pe_exp_read(BCM54210PEState *s, unsigned reg)
{
    switch (reg) {
    case EXP_INTR_STATUS:
        return (s->heartbeat ? INTR_HEARTBEAT : 0) |
               (s->tx_count ? INTR_TX : 0);
    case EXP_RX_TS_CAPTURE:
    case EXP_HB_REG_4:
        return 0;                       /* [RE] measured */
    default:
        return s->exp[reg];
    }
}

/* Spread @time over the registers that show it, the lowest part first */
static void bcm54210pe_show(BCM54210PEState *s, unsigned reg, unsigned reg3,
                            PTPTime time)
{
    s->exp[reg] = time.ns;
    s->exp[reg + 1] = time.ns >> 16;
    s->exp[reg + 2] = time.sec;
    s->exp[reg3] = time.sec >> 16;
}

static void bcm54210pe_exp_write(BCM54210PEState *s, unsigned reg,
                                 uint16_t value, int64_t when)
{
    const BCM54210PETimestamp *tx;

    switch (reg) {
    case EXP_NSE_CTRL:
        bcm54210pe_set_nse(s, value, when);
        return;
    case EXP_HB_STAT_CTRL:
        if (value & HB_READ_START) {
            if (!(s->exp[EXP_DPLL_SELECT] & DPLL_HB_SEC_NS)) {
                qemu_log_mask(LOG_UNIMP, "bcm54210pe: heartbeat time stamps "
                              "other than seconds and nanoseconds\n");
            }
            bcm54210pe_show(s, EXP_HB_REG_0, EXP_HB_REG_3, s->heartbeat_time);
        }
        if (value & HB_READ_END) {
            s->heartbeat = false;
        }
        break;
    case EXP_TS_READ_CTRL:
        if ((value & TS_READ_START) && s->tx_count) {
            tx = &s->tx[s->tx_first];
            bcm54210pe_show(s, EXP_TS_REG_0, EXP_TS_REG_3, tx->time);
            s->exp[EXP_TS_INFO_0] = tx->sequence_id;
            s->exp[EXP_TS_INFO_1] = tx->type << 12 | TS_INFO_1_TX;
        }
        if ((value & TS_READ_END) && s->tx_count) {
            s->tx_first = (s->tx_first + 1) % BCM54210PE_MAX_TX_STORE;
            s->tx_count--;
        }
        break;
    case EXP_INTR_STATUS:
    case EXP_HB_REG_0 ... EXP_HB_REG_0 + 2:
    case EXP_HB_REG_3 ... EXP_HB_REG_4:
    case EXP_TS_REG_0 ... EXP_TS_REG_0 + 2:
    case EXP_TS_REG_3:
    case EXP_TS_INFO_0 ... EXP_TS_INFO_1:
        qemu_log_mask(LOG_GUEST_ERROR, "bcm54210pe: write to read-only "
                      "register 0x%03x\n", reg);
        return;
    }
    s->exp[reg] = value;
}

static uint16_t bcm54210pe_read(GemPhyState *phy, unsigned reg, int64_t when)
{
    BCM54210PEState *s = BCM54210PE(phy);
    unsigned sel = s->regs[REG_EXP_SEL] % BCM54210PE_NUM_EXP_REGS;
    uint16_t value = s->regs[reg];

    switch (reg) {
    case REG_EXP_DATA:
        value = bcm54210pe_exp_read(s, sel);
        trace_bcm54210pe_exp_read(when, sel, value);
        break;
    case REG_AUX_CTL:
        sel = value & 7;
        value = (s->aux[sel] & ~7) | sel;
        break;
    case REG_ISR:
        s->regs[REG_ISR] = 0;
        bcm54210pe_update_irq(s);
        break;
    case REG_SHADOW:
        sel = extract32(value, 10, 5);
        value = sel << 10 | s->shadow[sel];
        break;
    }
    return value;
}

static void bcm54210pe_write(GemPhyState *phy, unsigned reg, uint16_t value,
                             int64_t when)
{
    BCM54210PEState *s = BCM54210PE(phy);
    unsigned sel = s->regs[REG_EXP_SEL] % BCM54210PE_NUM_EXP_REGS;

    switch (reg) {
    case REG_EXP_DATA:
        trace_bcm54210pe_exp_write(when, sel, value);
        bcm54210pe_exp_write(s, sel, value, when);
        return;
    case REG_AUX_CTL:
        /* Writing 7 without the enable selects what to read, in 14:12 */
        sel = value & 7;
        if (sel == AUX_CTL_MISC && !(value & AUX_CTL_MISC_WREN)) {
            sel = extract32(value, 12, 3);
        } else {
            s->aux[sel] = value & ~7;
        }
        s->regs[reg] = sel;
        return;
    case REG_SHADOW:
        if (value & SHADOW_WRITE) {
            s->shadow[extract32(value, 10, 5)] = extract32(value, 0, 10);
        }
        break;
    case REG_ISR:
        return;
    }
    s->regs[reg] = value;
    if (reg == REG_ECR || reg == REG_IMR) {
        bcm54210pe_update_irq(s);
    }
}

/* Whether the PHY looks into the frame @buf; then, the message's mode */
static bool bcm54210pe_recognize(const uint8_t *buf, size_t len,
                                 uint16_t modes, PTPFrame *ptp, unsigned *mode)
{
    if (!ptp_frame_parse(buf, len, ptp) || !ptp->event || ptp->minor) {
        return false;
    }
    *mode = extract32(modes, 2 * ptp->type, 2);
    return true;
}

/* Replace the 8 bytes at @p in the message, and mend its UDP checksum */
static void bcm54210pe_replace(uint8_t *buf, const PTPFrame *ptp, uint8_t *p,
                               uint64_t value)
{
    uint8_t *checksum = buf + ptp->udp + 6;
    uint32_t sum;

    if (ptp->udp && lduw_be_p(checksum)) {
        /* RFC 1624: ~(~old checksum + ~old data + new data) */
        sum = (uint16_t)~lduw_be_p(checksum);
        for (int i = 0; i < 8; i += 2) {
            sum += (uint16_t)~lduw_be_p(p + i);
            sum += extract64(value, 48 - 8 * i, 16);
        }
        sum = (sum & 0xffff) + (sum >> 16);
        sum = (sum & 0xffff) + (sum >> 16);
        stw_be_p(checksum, (uint16_t)~sum ? (uint16_t)~sum : 0xffff);
    }
    stq_be_p(p, value);
}

/* Add @ns to the 48 bits of nanoseconds of the correctionField */
static void bcm54210pe_correct(uint8_t *buf, const PTPFrame *ptp, uint64_t ns)
{
    uint8_t *p = buf + ptp->header + PTP_HDR_CORRECTION;

    bcm54210pe_replace(buf, ptp, p, ldq_be_p(p) + (ns << 16));
}

static void bcm54210pe_transmit(GemPhyState *phy, uint8_t *buf, size_t len,
                                int64_t when)
{
    BCM54210PEState *s = BCM54210PE(phy);
    BCM54210PETimestamp *tx;
    PTPFrame ptp;
    PTPTime time;
    unsigned mode;

    if (!(s->exp[EXP_SLICE_CTRL] & SLICE_TX_EN) ||
        !(s->exp[EXP_TIME_SYNC] & 1) ||
        !bcm54210pe_recognize(buf, len, s->exp[EXP_TX_EVENT_MODE], &ptp,
                              &mode)) {
        return;
    }

    when += s->egress_latency;
    time = ptp_clock_get(&s->clock, when);
    trace_bcm54210pe_transmit(when, ptp.type, ptp.sequence_id, mode, time.sec,
                              time.ns);

    if (mode == MODE_UPDATE_CORRECTION) {
        bcm54210pe_correct(buf, &ptp, bcm54210pe_local(s, when));
    } else if (mode == MODE_TIMESTAMP &&
               len >= ptp.header + PTP_HDR_LEN + PTP_TIMESTAMP_LEN) {
        ptp_timestamp_put(buf + ptp.header + PTP_HDR_LEN, time);
        if (ptp.udp) {
            stw_be_p(buf + ptp.udp + 6, 0);
        }
    }

    if (!(s->exp[EXP_TX_TS_CAPTURE] & 1)) {
        return;
    }
    if (s->tx_count >= s->tx_depth) {
        qemu_log_mask(LOG_GUEST_ERROR, "bcm54210pe: %" PRIu32 " transmit time "
                      "stamps not read, another lost\n", s->tx_count);
        return;
    }
    tx = &s->tx[(s->tx_first + s->tx_count++) % BCM54210PE_MAX_TX_STORE];
    tx->time = time;
    tx->type = ptp.type;
    tx->sequence_id = ptp.sequence_id;
}

static size_t bcm54210pe_receive(GemPhyState *phy, const uint8_t *buf,
                                 size_t len, uint8_t *out, size_t max,
                                 int64_t when)
{
    static const uint16_t enable[] = {
        [PTP_OVER_ETHERNET] = RX_CTL_L2,
        [PTP_OVER_UDP4] = RX_CTL_UDP4,
        [PTP_OVER_UDP6] = RX_CTL_UDP6,
    };
    BCM54210PEState *s = BCM54210PE(phy);
    PTPFrame ptp;
    PTPTime time;
    unsigned mode;
    size_t body;

    if (!(s->exp[EXP_SLICE_CTRL] & SLICE_RX_EN) ||
        !(s->exp[EXP_TIME_SYNC] & 1) || len > max - INSERTED_LEN ||
        !bcm54210pe_recognize(buf, len, s->exp[EXP_RX_EVENT_MODE], &ptp,
                              &mode) ||
        !(s->exp[EXP_RX_CTL] & enable[ptp.transport]) || mode == MODE_NONE) {
        return 0;
    }

    when += s->ingress_latency;
    time = ptp_clock_get(&s->clock, when);
    trace_bcm54210pe_receive(when, ptp.type, ptp.sequence_id, mode, time.sec,
                             time.ns);

    if (mode == MODE_UPDATE_CORRECTION) {
        memcpy(out, buf, len);
        bcm54210pe_correct(out, &ptp, -bcm54210pe_local(s, when));
        return len;
    }

    /* The lengths in the headers stay as they are */
    body = ptp.header + PTP_HDR_LEN;
    memcpy(out, buf, body);
    if (mode == MODE_TIMESTAMP) {
        stl_be_p(out + body, time.sec);
        stl_be_p(out + body + 4, time.ns);
    } else {
        stq_be_p(out + body, bcm54210pe_local(s, when));
    }
    memcpy(out + body + INSERTED_LEN, buf + body, len - body);
    if (ptp.transport == PTP_OVER_UDP4) {
        stw_be_p(out + ptp.udp + 6, 0);
    }
    return len + INSERTED_LEN;
}

/* The oscillator behind both times, which may need the carrier */
static void bcm54210pe_update_oscillator(BCM54210PEState *s, int64_t now)
{
    uint32_t hz = s->link || !s->clock_needs_link ? CLOCK_HZ : 0;

    bcm54210pe_run(s, now);
    ptp_clock_set_oscillator(&s->clock, now, hz, s->clock_error_ppt);
    ptp_clock_set_oscillator(&s->local, now, hz, s->clock_error_ppt);
    bcm54210pe_schedule(s, now);
}

static void bcm54210pe_link(GemPhyState *phy, bool up)
{
    BCM54210PEState *s = BCM54210PE(phy);

    if (s->link == up) {
        return;
    }
    s->link = up;
    s->regs[REG_ISR] |= INT_LINK;
    bcm54210pe_update_irq(s);
    bcm54210pe_update_oscillator(s, bcm54210pe_now());
}

/* The registers whose reset values are known, or that Linux relies on */
static void bcm54210pe_soft_reset(GemPhyState *phy)
{
    BCM54210PEState *s = BCM54210PE(phy);
    int64_t now = bcm54210pe_now();

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->shadow, 0, sizeof(s->shadow));
    memset(s->aux, 0, sizeof(s->aux));
    memset(s->exp, 0, sizeof(s->exp));
    s->regs[REG_ECR] = ECR_INT_MASK;
    s->regs[REG_IMR] = 0xffff;          /* bcm54xx_config_init() */
    s->exp[EXP_TX_CTL] = 0xc000;
    s->exp[EXP_RX_CTL] = 0x000f;

    s->heartbeat = false;
    s->nco_freq = NOMINAL_INCREMENT >> 4;
    s->sync_in_edges = 0;
    s->tx_first = 0;
    s->tx_count = 0;
    s->target = 0;
    s->interval = 0;
    s->width = 0;
    s->armed = false;
    s->matched = false;
    s->edge = INT64_MAX;
    s->out_level = false;

    ptp_clock_reset(&s->clock, now);
    ptp_clock_reset(&s->local, now);
    ptp_clock_set_increment(&s->clock, now, NOMINAL_INCREMENT);
    ptp_clock_set_increment(&s->local, now, NOMINAL_INCREMENT);
    bcm54210pe_update_oscillator(s, now);
    bcm54210pe_update_pin(s, now);
    bcm54210pe_update_irq(s);
}

/* The reset pin, active low */
static void bcm54210pe_set_reset(void *opaque, int n, int level)
{
    if (!level) {
        bcm54210pe_soft_reset(GEM_PHY(opaque));
    }
}

static void bcm54210pe_reset_hold(Object *obj, ResetType type)
{
    bcm54210pe_soft_reset(GEM_PHY(obj));
}

static void bcm54210pe_realize(DeviceState *dev, Error **errp)
{
    BCM54210PEState *s = BCM54210PE(dev);

    if (!s->tx_depth || s->tx_depth > BCM54210PE_MAX_TX_STORE) {
        error_setg(errp, "tx-timestamps must be between 1 and %d",
                   BCM54210PE_MAX_TX_STORE);
        return;
    }
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, bcm54210pe_tick, s);
}

static void bcm54210pe_get_error(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    visit_type_int64(v, name, &BCM54210PE(obj)->clock_error_ppt, errp);
}

static void bcm54210pe_set_error(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    BCM54210PEState *s = BCM54210PE(obj);

    if (ptp_visit_error_ppt(v, name, &s->clock_error_ppt, errp) &&
        DEVICE(obj)->realized) {
        bcm54210pe_update_oscillator(s, bcm54210pe_now());
    }
}

static char *bcm54210pe_get_time(Object *obj, Error **errp)
{
    return ptp_clock_describe(&BCM54210PE(obj)->clock, bcm54210pe_now());
}

static const VMStateDescription vmstate_bcm54210pe_timestamp = {
    .name = "bcm54210pe-timestamp",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(time, BCM54210PETimestamp, 1, vmstate_ptp_time,
                       PTPTime),
        VMSTATE_UINT16(sequence_id, BCM54210PETimestamp),
        VMSTATE_UINT8(type, BCM54210PETimestamp),
        VMSTATE_END_OF_LIST()
    }
};

static bool bcm54210pe_post_load(void *opaque, int version_id, Error **errp)
{
    BCM54210PEState *s = opaque;

    if (s->tx_first >= BCM54210PE_MAX_TX_STORE ||
        s->tx_count > BCM54210PE_MAX_TX_STORE) {
        error_setg(errp, "bcm54210pe: bad transmit time stamp store");
        return false;
    }
    return true;
}

static const VMStateDescription vmstate_bcm54210pe = {
    .name = TYPE_BCM54210PE,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load_errp = bcm54210pe_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_INT64(clock_error_ppt, BCM54210PEState),
        VMSTATE_BOOL(link, BCM54210PEState),
        VMSTATE_UINT16_ARRAY(regs, BCM54210PEState, 32),
        VMSTATE_UINT16_ARRAY(shadow, BCM54210PEState, 32),
        VMSTATE_UINT16_ARRAY(aux, BCM54210PEState, 8),
        VMSTATE_UINT16_ARRAY(exp, BCM54210PEState, BCM54210PE_NUM_EXP_REGS),
        VMSTATE_STRUCT(clock, BCM54210PEState, 1, vmstate_ptp_clock, PTPClock),
        VMSTATE_STRUCT(local, BCM54210PEState, 1, vmstate_ptp_clock, PTPClock),
        VMSTATE_UINT32(nco_freq, BCM54210PEState),
        VMSTATE_BOOL(heartbeat, BCM54210PEState),
        VMSTATE_INT64(heartbeat_when, BCM54210PEState),
        VMSTATE_STRUCT(heartbeat_time, BCM54210PEState, 1, vmstate_ptp_time,
                       PTPTime),
        VMSTATE_UINT32(sync_in_edges, BCM54210PEState),
        VMSTATE_STRUCT_ARRAY(tx, BCM54210PEState, BCM54210PE_MAX_TX_STORE, 1,
                             vmstate_bcm54210pe_timestamp,
                             BCM54210PETimestamp),
        VMSTATE_UINT32(tx_first, BCM54210PEState),
        VMSTATE_UINT32(tx_count, BCM54210PEState),
        VMSTATE_BOOL(ext_level, BCM54210PEState),
        VMSTATE_BOOL(out_level, BCM54210PEState),
        VMSTATE_BOOL(pin_level, BCM54210PEState),
        VMSTATE_UINT64(target, BCM54210PEState),
        VMSTATE_UINT32(interval, BCM54210PEState),
        VMSTATE_UINT32(width, BCM54210PEState),
        VMSTATE_BOOL(armed, BCM54210PEState),
        VMSTATE_BOOL(matched, BCM54210PEState),
        VMSTATE_INT64(edge, BCM54210PEState),
        VMSTATE_TIMER_PTR(timer, BCM54210PEState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property bcm54210pe_properties[] = {
    /* [SP] estimates 265 ns in and none out, within some 10 ns */
    DEFINE_PROP_UINT32("ingress-latency", BCM54210PEState, ingress_latency,
                       265),
    DEFINE_PROP_UINT32("egress-latency", BCM54210PEState, egress_latency, 0),
    /* Both together are 40 ns, measured; [SP] on how that divides */
    DEFINE_PROP_UINT32("sync-in-latency", BCM54210PEState, sync_in_latency,
                       32),
    DEFINE_PROP_UINT32("sync-out-latency", BCM54210PEState, sync_out_latency,
                       8),
    /* Assumed: no source says how many */
    DEFINE_PROP_UINT32("tx-timestamps", BCM54210PEState, tx_depth, 8),
    DEFINE_PROP_BOOL("clock-needs-link", BCM54210PEState, clock_needs_link,
                     true),
};

static void bcm54210pe_init(Object *obj)
{
    BCM54210PEState *s = BCM54210PE(obj);
    DeviceState *dev = DEVICE(obj);

    notifier_list_init(&s->watchers);
    qdev_init_gpio_in_named(dev, bcm54210pe_set_sync, "sync", 1);
    qdev_init_gpio_in_named(dev, bcm54210pe_set_reset, "reset", 1);
    qdev_init_gpio_out_named(dev, &s->sync_out, "sync-out", 1);
    qdev_init_gpio_out_named(dev, &s->interrupt, "int", 1);
}

static void bcm54210pe_finalize(Object *obj)
{
    timer_free(BCM54210PE(obj)->timer);
}

static void bcm54210pe_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    GemPhyClass *pc = GEM_PHY_CLASS(klass);

    dc->desc = "Broadcom BCM54210PE Ethernet PHY";
    dc->realize = bcm54210pe_realize;
    dc->vmsd = &vmstate_bcm54210pe;
    device_class_set_props(dc, bcm54210pe_properties);
    rc->phases.hold = bcm54210pe_reset_hold;
    pc->read = bcm54210pe_read;
    pc->write = bcm54210pe_write;
    pc->soft_reset = bcm54210pe_soft_reset;
    pc->link = bcm54210pe_link;
    pc->transmit = bcm54210pe_transmit;
    pc->receive = bcm54210pe_receive;

    object_class_property_add(klass, "clock-error-ppt", "int",
                              &int64_type_info, bcm54210pe_get_error,
                              bcm54210pe_set_error, NULL, NULL);
    object_class_property_set_description(klass, "clock-error-ppt",
        "Frequency error of the clock, in parts in 10^12");
    object_class_property_add_str(klass, "clock-time", bcm54210pe_get_time,
                                  NULL);
    object_class_property_set_description(klass, "clock-time",
        "QEMU's virtual clock and the time the PHY shows at that moment");
}

static const TypeInfo bcm54210pe_types[] = {
    {
        .name           = TYPE_BCM54210PE,
        .parent         = TYPE_GEM_PHY,
        .instance_size  = sizeof(BCM54210PEState),
        .instance_init  = bcm54210pe_init,
        .instance_finalize = bcm54210pe_finalize,
        .class_init     = bcm54210pe_class_init,
    },
};

DEFINE_TYPES(bcm54210pe_types)
