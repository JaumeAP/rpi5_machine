/*
 * QTest for the hardware clocks behind a Raspberry Pi's Ethernet
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Under qtest QEMU_CLOCK_VIRTUAL only moves when a test steps it, so what a
 * clock shows is exact, and follows from its registers' definitions: the
 * comments say which. The register layouts are those of Linux's macb.h and
 * bcm-phy-ptp.c, and of the BCM54210PE notes the PHY's model names.
 */

#include "qemu/osdep.h"
#include <sys/socket.h>
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define PI5                     "-machine raspi5b,pcie2-preinit=on -m 1G"

#define SECOND                  1000000000LL
#define MILLISECOND             1000000LL

#define RP1_PERIPH              0x1f00000000ULL
#define PCI_RAM                 0x1000000000ULL

/* The Ethernet MAC */
#define GEM                     (RP1_PERIPH + 0x100000)
#define NWCTRL                  0x000
#define NWCTRL_RX               BIT(2)
#define NWCTRL_TX               BIT(3)
#define NWCTRL_MDIO             BIT(4)
#define NWCTRL_TX_START         BIT(9)
#define NWCTRL_PTP_UNICAST      BIT(20)
#define NWCTRL_ONE_STEP         BIT(24)
#define NWCFG                   0x004
#define NWCFG_FCS_REMOVE        BIT(17)
#define NWSTATUS                0x008
#define NWSTATUS_IDLE           BIT(2)
#define DMACFG                  0x010
#define DMACFG_RX_BUF(size)     ((size) / 64 << 16)
#define DMACFG_RX_EXT           BIT(28)
#define DMACFG_TX_EXT           BIT(29)
#define DMACFG_ADDR_64          BIT(30)
#define RXQBASE                 0x018
#define TXQBASE                 0x01c
#define ISR                     0x024
#define IER                     0x028
#define IDR                     0x02c
#define ISR_SYNC_RX             BIT(19)
#define ISR_DELAY_REQ_TX        BIT(20)
#define ISR_SYNC_TX             BIT(21)
#define ISR_PDELAY_REQ_RX       BIT(22)
#define ISR_SECOND              BIT(26)
#define ISR_COMPARE             BIT(29)
#define PHYMNTNC                0x034
#define RXPTPUNI                0x0d4
#define TSU_CMP_NS              0x0dc
#define TSU_CMP_SEC             0x0e0
#define TSU_INCR_SUB_NS         0x1bc
#define TSU_SEC_HI              0x1c0
#define TSU_SEC                 0x1d0
#define TSU_NS                  0x1d4
#define TSU_ADJUST              0x1d8
#define TSU_ADJUST_SUBTRACT     BIT(31)
#define TSU_INCR                0x1dc
/* When the last event message passed: seconds, and nanoseconds after them */
#define TSU_EVENT_TX            0x1e0
#define TSU_EVENT_RX            0x1e8
#define TSU_PEER_RX             0x1f8
#define DCFG5                   0x290
#define DCFG5_TSU               BIT(8)
#define TBQPH                   0x4c8
#define TXBDCTRL                0x4cc
#define RXBDCTRL                0x4d0
#define BDCTRL_TS_PTP_EVENT     (1 << 4)
#define BDCTRL_TS_ALL           (3 << 4)
#define RBQPH                   0x4d4

/* Rings of extended descriptors of 6 words, in RAM */
#define TX_DESC                 0x200000
#define TX_BUF                  0x201000
#define RX_DESC                 0x202000
#define RX_BUF                  0x203000
#define RX_BUF_SIZE             1536
#define RX_NUM                  8
#define DESC_SIZE               24
#define TX_USED                 BIT(31)
#define TX_WRAP                 BIT(30)
#define TX_TS_VALID             BIT(23)
#define TX_LAST                 BIT(15)
#define RX_TS_VALID             BIT(2)
#define RX_WRAP                 BIT(1)
#define RX_USED                 BIT(0)

/* PTP messages */
#define SYNC                    0
#define DELAY_REQ               1
#define PDELAY_REQ              2
#define PDELAY_RESP             3
#define PTP_LEN                 54      /* of a Pdelay_Req or Pdelay_Resp */
#define L2_HDR                  14
#define UDP4_HDR                (14 + 20 + 8)
#define UDP6_HDR                (14 + 40 + 8)

typedef struct PTPTest {
    QTestState *qts;
    int peer;               /* the other end of the Ethernet cable */
    unsigned rx;            /* the next receive descriptor */
} PTPTest;

static uint32_t gem_readl(PTPTest *t, uint32_t reg)
{
    return qtest_readl(t->qts, GEM + reg);
}

static void gem_writel(PTPTest *t, uint32_t reg, uint32_t val)
{
    qtest_writel(t->qts, GEM + reg, val);
}

static void ptp_test_init(PTPTest *t, const char *machine, const char *args)
{
    int fds[2];

    g_assert_cmpint(socketpair(PF_UNIX, SOCK_STREAM, 0, fds), ==, 0);
    t->qts = qtest_initf("%s -nic socket,fd=%d,mac=52:54:00:52:50:31 %s",
                         machine, fds[1], args);
    close(fds[1]);
    t->peer = fds[0];
    t->rx = 0;
}

static void ptp_test_quit(PTPTest *t)
{
    qtest_quit(t->qts);
    close(t->peer);
}

/* Give the MAC its rings, as Linux does with 64-bit time stamping DMA */
static void ring_setup(PTPTest *t)
{
    qtest_memset(t->qts, TX_DESC, 0, DESC_SIZE);
    qtest_writel(t->qts, TX_DESC + 4, TX_USED | TX_WRAP);
    for (int i = 0; i < RX_NUM; i++) {
        uint64_t desc = RX_DESC + i * DESC_SIZE;

        qtest_memset(t->qts, desc, 0, DESC_SIZE);
        qtest_writel(t->qts, desc, (RX_BUF + i * RX_BUF_SIZE) |
                                   (i == RX_NUM - 1 ? RX_WRAP : 0));
        qtest_writel(t->qts, desc + 8, PCI_RAM >> 32);
    }
    gem_writel(t, NWCFG, NWCFG_FCS_REMOVE | BIT(4) /* promiscuous */);
    gem_writel(t, DMACFG, DMACFG_ADDR_64 | DMACFG_RX_EXT | DMACFG_TX_EXT |
                          DMACFG_RX_BUF(RX_BUF_SIZE));
    gem_writel(t, TXQBASE, TX_DESC);
    gem_writel(t, TBQPH, PCI_RAM >> 32);
    gem_writel(t, RXQBASE, RX_DESC);
    gem_writel(t, RBQPH, PCI_RAM >> 32);
    gem_writel(t, NWCTRL, NWCTRL_RX | NWCTRL_TX | NWCTRL_MDIO);
}

static void transmit(PTPTest *t, const uint8_t *frame, size_t len)
{
    qtest_memwrite(t->qts, TX_BUF, frame, len);
    qtest_memset(t->qts, TX_DESC, 0, DESC_SIZE);
    qtest_writel(t->qts, TX_DESC, TX_BUF);
    qtest_writel(t->qts, TX_DESC + 8, PCI_RAM >> 32);
    qtest_writel(t->qts, TX_DESC + 4, TX_WRAP | TX_LAST | len);
    gem_writel(t, NWCTRL, gem_readl(t, NWCTRL) | NWCTRL_TX_START);
    g_assert_true(qtest_readl(t->qts, TX_DESC + 4) & TX_USED);
}

/* What came out of the cable, past the frames QEMU announces a NIC with */
static size_t peer_recv(PTPTest *t, uint8_t *frame, size_t size)
{
    uint32_t len;

    do {
        g_assert_cmpint(recv(t->peer, &len, 4, MSG_WAITALL), ==, 4);
        len = be32_to_cpu(len);
        g_assert_cmpuint(len, <=, size);
        g_assert_cmpint(recv(t->peer, frame, len, MSG_WAITALL), ==, len);
    } while (lduw_be_p(frame + 12) == 0x8035 /* RARP */);
    return len;
}

/* Send a frame down the cable; the descriptor it is received in */
static uint64_t peer_send(PTPTest *t, const uint8_t *frame, size_t len)
{
    uint64_t desc = RX_DESC + t->rx++ * DESC_SIZE;
    uint32_t be_len = cpu_to_be32(len);

    g_assert_cmpuint(t->rx, <=, RX_NUM);
    g_assert_cmpint(send(t->peer, &be_len, 4, 0), ==, 4);
    g_assert_cmpint(send(t->peer, frame, len, 0), ==, len);
    for (int i = 0; !(qtest_readl(t->qts, desc) & RX_USED); i++) {
        g_assert_cmpint(i, <, 5000);
        g_usleep(1000);
    }
    return desc;
}

/*
 * A PTP message of the given type in a multicast frame: IEEE 1588-2019's
 * header (13.3) and a body of zeroes, with the addresses of its annexes
 */
static size_t ptp_message(uint8_t *frame, size_t l4, uint8_t type,
                          uint8_t version, uint16_t sequence)
{
    static const uint8_t l2_addr[] = { 0x01, 0x1b, 0x19, 0, 0, 0 };
    static const uint8_t ip4_addr[] = { 0x01, 0x00, 0x5e, 0, 1, 129 };
    static const uint8_t ip6_addr[] = { 0x33, 0x33, 0, 0, 1, 0x81 };
    uint8_t *ip = frame + 14, *udp = frame + l4 - 8, *ptp = frame + l4;

    memset(frame, 0, l4 + PTP_LEN);
    memcpy(frame + 6, "\x02\x00\x00\x00\x00\x02", 6);
    if (l4 == L2_HDR) {
        memcpy(frame, l2_addr, 6);
        stw_be_p(frame + 12, 0x88f7);
    } else {
        if (l4 == UDP4_HDR) {
            memcpy(frame, ip4_addr, 6);
            stw_be_p(frame + 12, 0x0800);
            ip[0] = 0x45;
            stw_be_p(ip + 2, 20 + 8 + PTP_LEN);
            ip[8] = 1;
            ip[9] = 17;
            stl_be_p(ip + 12, 0x0a000002);
            stl_be_p(ip + 16, 0xe0000181);
        } else {
            memcpy(frame, ip6_addr, 6);
            stw_be_p(frame + 12, 0x86dd);
            ip[0] = 0x60;
            stw_be_p(ip + 4, 8 + PTP_LEN);
            ip[6] = 17;
            ip[7] = 1;
        }
        stw_be_p(udp, 319);
        stw_be_p(udp + 2, 319);
        stw_be_p(udp + 4, 8 + PTP_LEN);
        stw_be_p(udp + 6, 0x1234);
    }
    ptp[0] = type;
    ptp[1] = version;
    stw_be_p(ptp + 2, PTP_LEN);
    stw_be_p(ptp + 30, sequence);
    for (int i = 34; i < PTP_LEN; i++) {
        ptp[i] = 0xa0 + i - 34;
    }
    return l4 + PTP_LEN;
}

/* What the MAC's timer shows, in nanoseconds */
static uint64_t tsu_time(PTPTest *t)
{
    return ((uint64_t)gem_readl(t, TSU_SEC_HI) << 32 | gem_readl(t, TSU_SEC)) *
           SECOND + gem_readl(t, TSU_NS);
}

/* Start it at @sec, as Linux does: 20 ns for each cycle of its 50 MHz */
static void tsu_start(PTPTest *t, uint64_t sec, uint32_t ns)
{
    gem_writel(t, TSU_NS, 0);
    gem_writel(t, TSU_SEC_HI, sec >> 32);
    gem_writel(t, TSU_SEC, sec);
    gem_writel(t, TSU_NS, ns);
    gem_writel(t, TSU_INCR_SUB_NS, 0);
    gem_writel(t, TSU_INCR, 20);
}

/* The time in the last words of an extended descriptor, after 64 bits */
static uint64_t desc_time(PTPTest *t, uint64_t desc)
{
    uint32_t ts1 = qtest_readl(t->qts, desc + 16);
    uint32_t ts2 = qtest_readl(t->qts, desc + 20);

    return ((ts2 & 0xf) << 2 | ts1 >> 30) * SECOND + (ts1 & 0x3fffffff);
}

static void test_tsu_clock(void)
{
    uint64_t t0;
    PTPTest t;

    ptp_test_init(&t, PI5, "");
    g_assert_true(gem_readl(&t, DCFG5) & DCFG5_TSU);

    /* It stands still until it has an increment */
    gem_writel(&t, TSU_SEC, 5);
    qtest_clock_step(t.qts, SECOND);
    g_assert_cmpuint(tsu_time(&t), ==, 5 * SECOND);

    /* 48 bits of seconds, and the carries into them */
    tsu_start(&t, 0x2ffffffffULL, 999999000);
    t0 = 0x2ffffffffULL * SECOND + 999999000;
    g_assert_cmpuint(tsu_time(&t), ==, t0);
    qtest_clock_step(t.qts, 1000);
    g_assert_cmpuint(tsu_time(&t), ==, t0 + 1000);
    g_assert_cmphex(gem_readl(&t, TSU_SEC_HI), ==, 3);
    /* It counts whole cycles of 20 ns */
    qtest_clock_step(t.qts, 19);
    g_assert_cmpuint(tsu_time(&t), ==, t0 + 1000);
    qtest_clock_step(t.qts, 1);
    g_assert_cmpuint(tsu_time(&t), ==, t0 + 1020);

    /* Adjust: bit 31 subtracts */
    gem_writel(&t, TSU_ADJUST, 1500);
    g_assert_cmpuint(tsu_time(&t), ==, t0 + 2520);
    gem_writel(&t, TSU_ADJUST, TSU_ADJUST_SUBTRACT | 3000);
    g_assert_cmpuint(tsu_time(&t), ==, t0 - 480);
    ptp_test_quit(&t);
}

/*
 * The increment's fraction: bits 15:0 are its upper 16 bits, 31:24 the lower
 * 8, and it takes effect as the whole nanoseconds are written.
 */
static void test_tsu_frequency(void)
{
    const uint32_t frac = 0x123456;     /* 2^-24 ns, 3555 ppm of 20 ns */
    PTPTest t;

    ptp_test_init(&t, PI5, "");
    tsu_start(&t, 0, 0);
    gem_writel(&t, TSU_INCR_SUB_NS, (frac & 0xff) << 24 | frac >> 8);
    qtest_clock_step(t.qts, SECOND);
    g_assert_cmpuint(tsu_time(&t), ==, SECOND);
    gem_writel(&t, TSU_INCR, 20);
    qtest_clock_step(t.qts, 10 * SECOND);
    /* 500 million cycles more */
    g_assert_cmpuint(tsu_time(&t), ==,
                     11 * SECOND + (500000000ULL * frac >> 24));

    /* A crystal 12.5 ppm fast: 50000625 cycles in a second */
    tsu_start(&t, 0, 0);
    qtest_qmp_assert_success(t.qts, "{ 'execute': 'qom-set', 'arguments': {"
        " 'path': '/machine/rp1/gem', 'property': 'tsu-error-ppt',"
        " 'value': 12500000 } }");
    qtest_clock_step(t.qts, SECOND);
    g_assert_cmpuint(tsu_time(&t), ==, 50000625 * 20ULL);
    ptp_test_quit(&t);
}

static void test_tsu_interrupts(void)
{
    PTPTest t;

    ptp_test_init(&t, PI5, "");
    tsu_start(&t, 100, 0);
    /* Bits 29:8 of the nanoseconds: 0x100000 is 268435456 ns */
    gem_writel(&t, TSU_CMP_NS, 0x100000);
    gem_writel(&t, TSU_CMP_SEC, 100);
    gem_writel(&t, IER, ISR_COMPARE | ISR_SECOND);
    qtest_clock_step(t.qts, 268435440);
    g_assert_cmphex(gem_readl(&t, ISR), ==, 0);
    qtest_clock_step(t.qts, 20);
    g_assert_cmphex(gem_readl(&t, ISR), ==, ISR_COMPARE);
    qtest_clock_step(t.qts, SECOND - 268435460 - 1);
    g_assert_cmphex(gem_readl(&t, ISR), ==, 0);
    qtest_clock_step(t.qts, 1);
    g_assert_cmphex(gem_readl(&t, ISR), ==, ISR_SECOND);
    qtest_clock_step(t.qts, SECOND);
    g_assert_cmphex(gem_readl(&t, ISR), ==, ISR_SECOND);
    gem_writel(&t, IDR, ISR_SECOND);
    qtest_clock_step(t.qts, SECOND);
    g_assert_cmphex(gem_readl(&t, ISR), ==, 0);
    ptp_test_quit(&t);
}

/* The time each frame passed, in the descriptors and the event registers */
static void test_tsu_frames(void)
{
    uint8_t frame[256], got[256];
    uint64_t desc;
    size_t len;
    PTPTest t;

    ptp_test_init(&t, PI5, "");
    ring_setup(&t);
    tsu_start(&t, 0x75, 0);
    gem_writel(&t, IER, 0x03fc0000);

    /* Not asked for, no time is stored */
    len = ptp_message(frame, L2_HDR, SYNC, 2, 1);
    qtest_clock_step(t.qts, 1000);
    transmit(&t, frame, len);
    g_assert_false(qtest_readl(t.qts, TX_DESC + 4) & TX_TS_VALID);
    g_assert_cmpuint(peer_recv(&t, got, sizeof(got)), ==, len);
    g_assert_cmpmem(got, len, frame, len);
    g_assert_cmphex(gem_readl(&t, ISR), ==, ISR_SYNC_TX);
    g_assert_cmphex(gem_readl(&t, TSU_EVENT_TX), ==, 0x75);
    g_assert_cmpuint(gem_readl(&t, TSU_EVENT_TX + 4), ==, 1000);

    /* All frames, as Linux sets it: 6 bits of the seconds, 0x35 of 0x75 */
    gem_writel(&t, TXBDCTRL, BDCTRL_TS_ALL);
    gem_writel(&t, RXBDCTRL, BDCTRL_TS_ALL);
    qtest_clock_step(t.qts, 1000);
    memset(frame, 0xff, 6);
    stw_be_p(frame + 12, 0x88b5);
    transmit(&t, frame, 60);
    g_assert_true(qtest_readl(t.qts, TX_DESC + 4) & TX_TS_VALID);
    g_assert_cmpuint(desc_time(&t, TX_DESC), ==, 0x35 * SECOND + 2000);
    peer_recv(&t, got, sizeof(got));

    qtest_clock_step(t.qts, 1000);
    desc = peer_send(&t, frame, 60);
    g_assert_true(qtest_readl(t.qts, desc) & RX_TS_VALID);
    g_assert_cmpuint(desc_time(&t, desc), ==, 0x35 * SECOND + 3000);

    /* PTP events alone: over UDP, and in a version 2.1 message too */
    gem_writel(&t, RXBDCTRL, BDCTRL_TS_PTP_EVENT);
    desc = peer_send(&t, frame, 60);
    g_assert_false(qtest_readl(t.qts, desc) & RX_TS_VALID);
    g_assert_cmphex(gem_readl(&t, ISR), ==, 0);
    qtest_clock_step(t.qts, 1000);
    len = ptp_message(frame, UDP4_HDR, SYNC, 0x12, 2);
    desc = peer_send(&t, frame, len);
    g_assert_true(qtest_readl(t.qts, desc) & RX_TS_VALID);
    g_assert_cmpuint(desc_time(&t, desc), ==, 0x35 * SECOND + 4000);
    g_assert_cmphex(gem_readl(&t, ISR), ==, ISR_SYNC_RX);
    g_assert_cmpuint(gem_readl(&t, TSU_EVENT_RX + 4), ==, 4000);
    qtest_clock_step(t.qts, 1000);
    len = ptp_message(frame, UDP6_HDR, PDELAY_REQ, 2, 3);
    peer_send(&t, frame, len);
    g_assert_cmphex(gem_readl(&t, ISR), ==, ISR_PDELAY_REQ_RX);
    g_assert_cmpuint(gem_readl(&t, TSU_PEER_RX + 4), ==, 5000);
    g_assert_cmpuint(gem_readl(&t, TSU_EVENT_RX + 4), ==, 4000);

    /* To a unicast address, only the one it is given */
    ptp_message(frame, UDP4_HDR, SYNC, 2, 4);
    frame[0] = 0x52;
    stl_be_p(frame + 14 + 16, 0x0a000001);
    desc = peer_send(&t, frame, UDP4_HDR + PTP_LEN);
    g_assert_false(qtest_readl(t.qts, desc) & RX_TS_VALID);
    gem_writel(&t, RXPTPUNI, 0x0a000001);
    gem_writel(&t, NWCTRL, gem_readl(&t, NWCTRL) | NWCTRL_PTP_UNICAST);
    desc = peer_send(&t, frame, UDP4_HDR + PTP_LEN);
    g_assert_true(qtest_readl(t.qts, desc) & RX_TS_VALID);

    /* One-step: a Sync carries the time it leaves, other messages do not */
    gem_writel(&t, NWCTRL, gem_readl(&t, NWCTRL) | NWCTRL_ONE_STEP);
    ptp_message(frame, L2_HDR, DELAY_REQ, 2, 5);
    transmit(&t, frame, L2_HDR + PTP_LEN);
    len = peer_recv(&t, got, sizeof(got));
    g_assert_cmpmem(got, len, frame, L2_HDR + PTP_LEN);
    ptp_message(frame, L2_HDR, SYNC, 2, 6);
    transmit(&t, frame, L2_HDR + PTP_LEN);
    peer_recv(&t, got, sizeof(got));
    g_assert_cmphex(lduw_be_p(got + L2_HDR + 34), ==, 0);
    g_assert_cmphex(ldl_be_p(got + L2_HDR + 36), ==, 0x75);
    g_assert_cmpuint(ldl_be_p(got + L2_HDR + 40), ==, 5000);
    ptp_test_quit(&t);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/rp1-ptp/tsu/clock", test_tsu_clock);
    qtest_add_func("/rp1-ptp/tsu/frequency", test_tsu_frequency);
    qtest_add_func("/rp1-ptp/tsu/interrupts", test_tsu_interrupts);
    qtest_add_func("/rp1-ptp/tsu/frames", test_tsu_frames);

    return g_test_run();
}
