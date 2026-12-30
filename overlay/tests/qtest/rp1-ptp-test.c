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
#include "move-machine.h"
#include "qobject/qdict.h"

#define PI5                     "-machine raspi5b,pcie2-preinit=on -m 1G"

#define CM5                     "-machine raspi-cm5,pcie2-preinit=on -m 1G"
#define PHY                     "/machine/phy"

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
#define NWCFG_MDC_DIV_96        (5 << 18)
#define NWSTATUS                0x008
#define NWSTATUS_IDLE           BIT(2)
#define DMACFG                  0x010
#define DMACFG_RX_BUF(size)     ((size) / 64 << 16)
#define DMACFG_TX_SUM           BIT(11)
#define DMACFG_RX_EXT           BIT(28)
#define DMACFG_TX_EXT           BIT(29)
#define DMACFG_ADDR_64          BIT(30)
#define RXQBASE                 0x018
#define TXQBASE                 0x01c
#define ISR                     0x024
#define IER                     0x028
#define IDR                     0x02c
#define ISR_MDIO                BIT(0)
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
#define BDCTRL_TS_PTP           (2 << 4)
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
#define TX_NO_CRC               BIT(16)
#define TX_LAST                 BIT(15)
#define RX_TS_VALID             BIT(2)
#define RX_WRAP                 BIT(1)
#define RX_USED                 BIT(0)

/* PTP messages */
#define SYNC                    0
#define DELAY_REQ               1
#define PDELAY_REQ              2
#define PDELAY_RESP             3
#define FOLLOW_UP               8
#define PTP_LEN                 54      /* of a Pdelay_Req or Pdelay_Resp */
#define L2_HDR                  14
#define UDP4_HDR                (14 + 20 + 8)
#define UDP6_HDR                (14 + 40 + 8)

/* MDIO: IEEE 802.3, clause 22 */
#define MDIO_WRITE              1
#define MDIO_READ               2
#define MDIO_NS                 (64 * 96 * 5)

/* The PHY's registers, and its expansion registers behind two of them */
#define PHY_ECR                 0x10
#define PHY_EXP_DATA            0x15
#define PHY_EXP_SEL             0x17
#define PHY_ISR                 0x1a
#define PHY_IMR                 0x1b
#define PHY_INT_LINK            BIT(1)
#define SLICE_CTRL              0x810
#define TX_EVENT_MODE           0x811
#define RX_EVENT_MODE           0x819
#define TX_TS_CAPTURE           0x821
#define TIME_CODE_0             0x854
#define DPLL_SELECT             0x85b
#define DPLL_HB_SEC_NS          BIT(6)
#define SHADOW_LOAD             0x85d
#define LOAD_FREQUENCY          BIT(6)
#define LOAD_LOCAL_TIME         BIT(7)
#define LOAD_SYNC_OUT           BIT(9)
#define LOAD_TIME_CODE          BIT(10)
#define INTR_STATUS             0x85f
#define INTR_HEARTBEAT          BIT(0)
#define INTR_TX                 BIT(1)
#define TX_CTL                  0x860
#define RX_CTL                  0x861
#define NCO_FREQ_LSB            0x873
#define NCO_TIME_0              0x875
#define NCO_TIME_2_CTRL         0x877
#define NCO_FREQ_MDIO_SEL       BIT(14)
#define SYNC_OUT_0              0x878
#define SYNC_IN_DIVIDER         0x87b
#define SYNOUT_TS_0             0x87c
#define NSE_CTRL                0x87f
#define NSE_SYNC_IN1            BIT(3)
#define NSE_CPU                 BIT(5)
#define NSE_INIT                BIT(12)
#define NSE_CAPTURE             BIT(13)
#define NSE_MODE_CPU            (3 << 14)
#define TS_READ_CTRL            0x885
#define HB_REG_0                0x886
#define TS_REG_0                0x889
#define TS_INFO_0               0x88c
#define HB_STAT_CTRL            0x88e
#define HB_READ_START           BIT(10)
#define HB_READ_END             BIT(11)
#define TS_REG_3                0x8c4
#define HB_REG_3                0x8ec
#define TIME_SYNC               0xff5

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
    t->qts = qtest_initf("%s -nic socket,id=cable,fd=%d,mac=52:54:00:52:50:31 %s",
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
    gem_writel(t, NWCFG, NWCFG_FCS_REMOVE | NWCFG_MDC_DIV_96 |
                         BIT(4) /* promiscuous */);
    gem_writel(t, DMACFG, DMACFG_ADDR_64 | DMACFG_RX_EXT | DMACFG_TX_EXT |
                          DMACFG_RX_BUF(RX_BUF_SIZE));
    gem_writel(t, TXQBASE, TX_DESC);
    gem_writel(t, TBQPH, PCI_RAM >> 32);
    gem_writel(t, RXQBASE, RX_DESC);
    gem_writel(t, RBQPH, PCI_RAM >> 32);
    gem_writel(t, NWCTRL, NWCTRL_RX | NWCTRL_TX | NWCTRL_MDIO);
}

static void transmit_as(PTPTest *t, const uint8_t *frame, size_t len,
                        uint32_t flags)
{
    qtest_memwrite(t->qts, TX_BUF, frame, len);
    qtest_memset(t->qts, TX_DESC, 0, DESC_SIZE);
    qtest_writel(t->qts, TX_DESC, TX_BUF);
    qtest_writel(t->qts, TX_DESC + 8, PCI_RAM >> 32);
    qtest_writel(t->qts, TX_DESC + 4, TX_WRAP | TX_LAST | flags | len);
    gem_writel(t, NWCTRL, gem_readl(t, NWCTRL) | NWCTRL_TX_START);
    g_assert_true(qtest_readl(t->qts, TX_DESC + 4) & TX_USED);
}

static void transmit(PTPTest *t, const uint8_t *frame, size_t len)
{
    transmit_as(t, frame, len, 0);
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
    /* Over the end of the second */
    gem_writel(&t, TSU_ADJUST, 999999999);
    g_assert_cmpuint(tsu_time(&t), ==, t0 - 480 + 999999999);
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

    /*
     * An event whose timer has not run yet is not lost as software writes to
     * the unit. No timer runs while the machine is stopped.
     */
    for (int i = 0; i < 4; i++) {
        tsu_start(&t, 200, 0);
        gem_writel(&t, TSU_CMP_NS, 0);
        gem_writel(&t, TSU_CMP_SEC, 201);
        gem_writel(&t, IER, ISR_COMPARE | ISR_SECOND);
        qtest_qmp_assert_success(t.qts, "{ 'execute': 'stop' }");
        qtest_clock_step(t.qts, SECOND + 1000);
        switch (i) {
        case 0:
            gem_writel(&t, TSU_ADJUST, 20);
            break;
        case 1:
            gem_writel(&t, TSU_CMP_SEC, 300);
            break;
        case 2:
            gem_writel(&t, IDR, ISR_COMPARE | ISR_SECOND);
            break;
        case 3:
            qtest_qmp_assert_success(t.qts, "{ 'execute': 'qom-set',"
                " 'arguments': { 'path': '/machine/rp1/gem',"
                " 'property': 'tsu-error-ppt', 'value': 0 } }");
            break;
        }
        qtest_qmp_assert_success(t.qts, "{ 'execute': 'cont' }");
        qtest_clock_step(t.qts, 1000);
        g_assert_cmphex(gem_readl(&t, ISR), ==, ISR_COMPARE | ISR_SECOND);
        gem_writel(&t, IDR, ISR_COMPARE | ISR_SECOND);
    }

    /* Back past 0, to the last of 2^48 seconds, and on to 0 */
    tsu_start(&t, 0, 0);
    gem_writel(&t, TSU_ADJUST, TSU_ADJUST_SUBTRACT | 1000);
    g_assert_cmphex(gem_readl(&t, TSU_SEC_HI), ==, 0xffff);
    g_assert_cmphex(gem_readl(&t, TSU_SEC), ==, 0xffffffff);
    gem_writel(&t, IER, ISR_SECOND);
    qtest_clock_step(t.qts, 1020);
    g_assert_cmphex(gem_readl(&t, ISR), ==, ISR_SECOND);
    g_assert_cmpuint(tsu_time(&t), <, 40);
    qtest_clock_step(t.qts, SECOND);
    g_assert_cmphex(gem_readl(&t, ISR), ==, ISR_SECOND);
    g_assert_cmphex(gem_readl(&t, TSU_SEC), ==, 1);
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

    /* A general message is no event, but it is PTP */
    len = ptp_message(frame, L2_HDR, FOLLOW_UP, 2, 3);
    desc = peer_send(&t, frame, len);
    g_assert_false(qtest_readl(t.qts, desc) & RX_TS_VALID);
    gem_writel(&t, RXBDCTRL, BDCTRL_TS_PTP);
    desc = peer_send(&t, frame, len);
    g_assert_true(qtest_readl(t.qts, desc) & RX_TS_VALID);
    gem_writel(&t, RXBDCTRL, BDCTRL_TS_PTP_EVENT);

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

/* In a VLAN a descriptor takes the time, and the event registers do not */
static void test_tsu_vlan(void)
{
    uint8_t frame[256];
    uint64_t desc;
    size_t len;
    PTPTest t;

    ptp_test_init(&t, PI5, "");
    ring_setup(&t);
    tsu_start(&t, 0x75, 0);
    gem_writel(&t, IER, 0x03fc0000);
    gem_writel(&t, RXBDCTRL, BDCTRL_TS_PTP_EVENT);
    len = ptp_message(frame, L2_HDR, SYNC, 2, 1);
    memmove(frame + 16, frame + 12, len - 12);
    stw_be_p(frame + 12, 0x8100);
    stw_be_p(frame + 14, 5);
    desc = peer_send(&t, frame, len + 4);
    g_assert_true(qtest_readl(t.qts, desc) & RX_TS_VALID);
    g_assert_cmphex(gem_readl(&t, ISR), ==, 0);
    ptp_test_quit(&t);
}

/* The time; asking for it takes 1 ns, since qtest only tells after a step */
static int64_t time_now(PTPTest *t)
{
    return qtest_clock_step(t->qts, 1);
}

/*
 * One MDIO frame, whose end is when the PHY acts: 64 cycles of the 200 MHz
 * clk_sys over 96. Returns the time then.
 */
static int64_t mdio(PTPTest *t, unsigned op, unsigned addr, unsigned reg,
                    uint16_t data)
{
    gem_writel(t, PHYMNTNC, BIT(30) | op << 28 | addr << 23 | reg << 18 |
                            BIT(17) | data);
    return qtest_clock_step(t->qts, MDIO_NS);
}

static int64_t phy_write(PTPTest *t, unsigned reg, uint16_t val)
{
    return mdio(t, MDIO_WRITE, 0, reg, val);
}

static uint16_t phy_read(PTPTest *t, unsigned reg)
{
    mdio(t, MDIO_READ, 0, reg, 0);
    return gem_readl(t, PHYMNTNC);
}

static int64_t exp_write(PTPTest *t, unsigned reg, uint16_t val)
{
    phy_write(t, PHY_EXP_SEL, reg);
    return phy_write(t, PHY_EXP_DATA, val);
}

static uint16_t exp_read(PTPTest *t, unsigned reg)
{
    phy_write(t, PHY_EXP_SEL, reg);
    return phy_read(t, PHY_EXP_DATA);
}

/* A framesync by the CPU, with these other bits of NSE_CTRL; when it was */
static int64_t framesync(PTPTest *t, uint16_t ctrl)
{
    exp_write(t, NSE_CTRL, NSE_MODE_CPU | ctrl);
    return exp_write(t, NSE_CTRL, NSE_MODE_CPU | ctrl | NSE_CPU);
}

/* Set the time as Linux does; when it was. @sec * SECOND must fit 48 bits. */
static int64_t phy_settime(PTPTest *t, uint32_t sec, uint16_t nco_ctrl)
{
    uint64_t local = sec * SECOND;

    exp_write(t, TIME_CODE_0, 0);
    exp_write(t, TIME_CODE_0 + 1, 0);
    exp_write(t, TIME_CODE_0 + 2, sec);
    exp_write(t, TIME_CODE_0 + 3, sec >> 16);
    exp_write(t, TIME_CODE_0 + 4, 0);
    exp_write(t, NCO_TIME_0, local >> 4);
    exp_write(t, NCO_TIME_0 + 1, local >> 20);
    exp_write(t, NCO_TIME_2_CTRL, local >> 36 | nco_ctrl);
    exp_write(t, SHADOW_LOAD, LOAD_TIME_CODE | LOAD_LOCAL_TIME);
    return framesync(t, NSE_INIT);
}

/* The heartbeat time stamp, in nanoseconds */
static uint64_t heartbeat_read(PTPTest *t)
{
    uint64_t ns, sec;

    exp_write(t, HB_STAT_CTRL, HB_READ_START);
    ns = exp_read(t, HB_REG_0) | exp_read(t, HB_REG_0 + 1) << 16;
    sec = exp_read(t, HB_REG_0 + 2) | exp_read(t, HB_REG_3) << 16;
    exp_write(t, HB_STAT_CTRL, HB_READ_END);
    exp_write(t, HB_STAT_CTRL, 0);
    return sec * SECOND + ns;
}

/* Read the clock with a framesync; when that was */
static int64_t phy_gettime(PTPTest *t, uint64_t *time)
{
    int64_t when = framesync(t, NSE_CAPTURE);

    g_assert_cmphex(exp_read(t, INTR_STATUS) & INTR_HEARTBEAT, ==, 1);
    *time = heartbeat_read(t);
    g_assert_cmphex(exp_read(t, INTR_STATUS) & INTR_HEARTBEAT, ==, 0);
    return when;
}

static void cm5_init(PTPTest *t, const char *args)
{
    ptp_test_init(t, CM5, args);
    ring_setup(t);
    exp_write(t, DPLL_SELECT, DPLL_HB_SEC_NS);
}

static void set_link(PTPTest *t, bool up)
{
    qtest_qmp_assert_success(t->qts, "{ 'execute': 'set_link', 'arguments': {"
                             " 'name': 'cable', 'up': %i } }", up);
}

static void test_phy_mdio(void)
{
    PTPTest t;

    ptp_test_init(&t, CM5, "");
    ring_setup(&t);
    g_assert_true(gem_readl(&t, NWSTATUS) & NWSTATUS_IDLE);

    /* The PHY is at address 0, with the ID of the Pi 5's at address 1 */
    g_assert_cmphex(phy_read(&t, 2), ==, 0x600d);
    g_assert_cmphex(phy_read(&t, 3), ==, 0x84a2);
    mdio(&t, MDIO_READ, 1, 2, 0);
    g_assert_cmphex(gem_readl(&t, PHYMNTNC) & 0xffff, ==, 0xffff);

    /* The MAC is busy as long as the frame takes */
    gem_readl(&t, ISR);
    gem_writel(&t, IER, ISR_MDIO);
    gem_writel(&t, PHYMNTNC, BIT(30) | MDIO_READ << 28 | 2 << 18 | BIT(17));
    qtest_clock_step(t.qts, MDIO_NS - 1);
    g_assert_false(gem_readl(&t, NWSTATUS) & NWSTATUS_IDLE);
    g_assert_cmphex(gem_readl(&t, ISR), ==, 0);
    qtest_clock_step(t.qts, 1);
    g_assert_true(gem_readl(&t, NWSTATUS) & NWSTATUS_IDLE);
    g_assert_cmphex(gem_readl(&t, ISR), ==, ISR_MDIO);
    g_assert_cmphex(gem_readl(&t, PHYMNTNC) & 0xffff, ==, 0x600d);

    /* Reset values that were read on boards */
    g_assert_cmphex(exp_read(&t, TX_CTL), ==, 0xc000);
    g_assert_cmphex(exp_read(&t, RX_CTL), ==, 0x000f);
    ptp_test_quit(&t);
}

static void test_phy_clock(void)
{
    /* Linux's freq for +100 ppm: 8 * 2^28 * 1.0001 */
    const uint32_t freq = 0x80000000 + 214748;
    int64_t t0, t1, t2, ticks;
    uint64_t time;
    PTPTest t;

    cm5_init(&t, "");
    t0 = phy_settime(&t, 0x12345, NCO_FREQ_MDIO_SEL);
    qtest_clock_step(t.qts, SECOND);
    t1 = phy_gettime(&t, &time);
    g_assert_cmpuint(time, ==, 0x12345 * SECOND + t1 - t0);

    /* A frequency acts from the framesync on, by ticks of 125 MHz */
    exp_write(&t, NCO_FREQ_LSB, freq & 0xffff);
    exp_write(&t, NCO_FREQ_LSB + 1, freq >> 16);
    exp_write(&t, NCO_TIME_2_CTRL, NCO_FREQ_MDIO_SEL);
    exp_write(&t, SHADOW_LOAD, LOAD_FREQUENCY);
    qtest_clock_step(t.qts, SECOND);
    t1 = framesync(&t, 0);
    exp_write(&t, SHADOW_LOAD, 0);
    qtest_clock_step(t.qts, SECOND);
    t2 = phy_gettime(&t, &time);
    ticks = (t2 - t1) / 8;
    g_assert_cmpuint(time, ==, 0x12345 * SECOND + t2 - t0 +
                               (ticks * 214748 >> 28));

    /* Setting the time keeps it, with the bit that selects it, or loses it */
    t0 = phy_settime(&t, 5, NCO_FREQ_MDIO_SEL);
    qtest_clock_step(t.qts, SECOND);
    t1 = phy_gettime(&t, &time);
    g_assert_cmpuint(time, ==, 5 * SECOND + t1 - t0 +
                               ((t1 - t0) / 8 * 214748 >> 28));
    t0 = phy_settime(&t, 5, 0);
    qtest_clock_step(t.qts, SECOND);
    t1 = phy_gettime(&t, &time);
    g_assert_cmpuint(time, ==, 5 * SECOND + t1 - t0);

    /* A crystal 8 ppm fast: 1000 ticks more in a second */
    qtest_qmp_assert_success(t.qts, "{ 'execute': 'qom-set', 'arguments': {"
        " 'path': '/machine/phy', 'property': 'clock-error-ppt',"
        " 'value': 8000000 } }");
    t0 = phy_settime(&t, 7, 0);
    qtest_clock_step(t.qts, SECOND);
    t1 = phy_gettime(&t, &time);
    g_assert_cmpuint(time, ==, 7 * SECOND + (t1 - t0) +
                               ((t1 - t0) / 8 * 8 / 1000000) * 8);

    /* Without NSE_INIT a framesync does not load the time */
    exp_write(&t, SHADOW_LOAD, LOAD_TIME_CODE);
    framesync(&t, 0);
    exp_write(&t, SHADOW_LOAD, 0);
    t2 = phy_gettime(&t, &time);
    g_assert_cmpuint(time / SECOND, ==, 8);

    /* Nor is there one while its bit stays at 1 */
    exp_write(&t, NSE_CTRL, NSE_MODE_CPU | NSE_CPU);
    exp_write(&t, NSE_CTRL, NSE_MODE_CPU | NSE_CPU | NSE_CAPTURE);
    g_assert_cmphex(exp_read(&t, INTR_STATUS), ==, 0);
    ptp_test_quit(&t);
}

/* Raise and lower the SYNC_OUT pin from outside; when it rose */
static int64_t pulse(PTPTest *t)
{
    int64_t when = time_now(t);

    qtest_set_irq_in(t->qts, PHY, "sync", 0, 1);
    qtest_clock_step(t->qts, 1000);
    qtest_set_irq_in(t->qts, PHY, "sync", 0, 0);
    return when;
}

static void test_phy_extts(void)
{
    const uint16_t extts = NSE_MODE_CPU | NSE_SYNC_IN1 | NSE_CAPTURE;
    int64_t t0, t1;
    uint64_t time;
    PTPTest t;

    cm5_init(&t, "");
    t0 = phy_settime(&t, 1000, NCO_FREQ_MDIO_SEL);
    exp_write(&t, SYNC_IN_DIVIDER, 1);

    /* Not selected, an edge does nothing */
    pulse(&t);
    g_assert_cmphex(exp_read(&t, INTR_STATUS), ==, 0);

    /* Then the rising one is stamped, 32 ns late, in ticks of 8 ns */
    exp_write(&t, NSE_CTRL, extts);
    qtest_clock_step(t.qts, 100000005);
    t1 = pulse(&t);
    g_assert_cmphex(exp_read(&t, INTR_STATUS), ==, INTR_HEARTBEAT);
    g_assert_cmphex(exp_read(&t, INTR_STATUS), ==, INTR_HEARTBEAT);
    g_assert_cmpuint(heartbeat_read(&t), ==,
                     1000 * SECOND + (t1 + 32 - t0) / 8 * 8);
    g_assert_cmphex(exp_read(&t, INTR_STATUS), ==, 0);

    /* An edge that is not read before the next is lost */
    pulse(&t);
    qtest_clock_step(t.qts, 100000);
    t1 = pulse(&t);
    g_assert_cmpuint(heartbeat_read(&t), ==,
                     1000 * SECOND + (t1 + 32 - t0) / 8 * 8);
    g_assert_cmphex(exp_read(&t, INTR_STATUS), ==, 0);

    /* So is one before the clock is read, whose time takes its place */
    pulse(&t);
    t1 = phy_gettime(&t, &time);
    g_assert_cmpuint(time, ==, 1000 * SECOND + (t1 - t0) / 8 * 8);

    /* One in every four edges */
    exp_write(&t, SYNC_IN_DIVIDER, 4);
    exp_write(&t, NSE_CTRL, extts);
    for (int i = 0; i < 3; i++) {
        pulse(&t);
    }
    g_assert_cmphex(exp_read(&t, INTR_STATUS), ==, 0);
    t1 = pulse(&t);
    g_assert_cmpuint(heartbeat_read(&t), ==,
                     1000 * SECOND + (t1 + 32 - t0) / 8 * 8);
    ptp_test_quit(&t);
}

/* Load a pulse at @target of the local time, as Linux does for each second */
static void perout_load(PTPTest *t, uint64_t target, unsigned width,
                        uint32_t interval, uint16_t mode, uint16_t others)
{
    exp_write(t, SYNC_OUT_0, interval);
    exp_write(t, SYNC_OUT_0 + 1, (width & 3) << 14 | interval >> 16);
    exp_write(t, SYNC_OUT_0 + 2, width << 7 | width >> 2);
    exp_write(t, SYNOUT_TS_0, target);
    exp_write(t, SYNOUT_TS_0 + 1, target >> 16);
    exp_write(t, SYNOUT_TS_0 + 2, target >> 32);
    exp_write(t, SHADOW_LOAD, LOAD_SYNC_OUT);
    framesync(t, NSE_INIT | mode);
    exp_write(t, NSE_CTRL, NSE_MODE_CPU | mode | others);
}

static void test_phy_perout(void)
{
    int64_t t0, now;
    uint64_t time;
    PTPTest t;

    cm5_init(&t, "");
    qtest_irq_intercept_out_named(t.qts, PHY, "sync-out");
    t0 = phy_settime(&t, 2000, NCO_FREQ_MDIO_SEL);
    exp_write(&t, SYNC_IN_DIVIDER, 1);

    /* A pulse of 511 * 8 ns, which the pin's own input stamps 40 ns late */
    perout_load(&t, 2000 * SECOND + SECOND / 2, 511, 0x3fffffff, 1,
                NSE_SYNC_IN1 | NSE_CAPTURE);
    now = time_now(&t);
    qtest_clock_step(t.qts, t0 + SECOND / 2 + 8 - 1 - now);
    g_assert_false(qtest_get_irq(t.qts, 0));
    qtest_clock_step(t.qts, 1);
    g_assert_true(qtest_get_irq(t.qts, 0));
    qtest_clock_step(t.qts, 4087);
    g_assert_true(qtest_get_irq(t.qts, 0));
    qtest_clock_step(t.qts, 1);
    g_assert_false(qtest_get_irq(t.qts, 0));
    g_assert_cmpuint(heartbeat_read(&t), ==, 2000 * SECOND + SECOND / 2 + 40);

    /* No other comes, without a new target and the mode's bit going up */
    qtest_clock_step(t.qts, 10 * SECOND);
    g_assert_cmphex(exp_read(&t, INTR_STATUS), ==, 0);

    /* A train: 1 ms apart, at any step of the clock */
    t0 = phy_settime(&t, 3000, NCO_FREQ_MDIO_SEL);
    perout_load(&t, 3000 * SECOND + 20 * MILLISECOND, 10,
                MILLISECOND / 8, 2, NSE_SYNC_IN1 | NSE_CAPTURE);
    now = time_now(&t);
    qtest_clock_step(t.qts, t0 + 25 * MILLISECOND + 200000 - now);
    g_assert_cmpuint(heartbeat_read(&t), ==,
                     3000 * SECOND + 25 * MILLISECOND + 40);

    /*
     * A framesync in the 8 ns between the time a pulse is for and its edge:
     * the pulse is on its way, and the train goes on after it
     */
    t0 = phy_settime(&t, 3500, NCO_FREQ_MDIO_SEL);
    perout_load(&t, 3500 * SECOND + 20 * MILLISECOND, 10, MILLISECOND / 8, 2,
                0);
    phy_write(&t, PHY_EXP_SEL, NSE_CTRL);
    now = time_now(&t);
    g_assert_cmpint(now, <, t0 + 19 * MILLISECOND);
    qtest_clock_step(t.qts, t0 + 20 * MILLISECOND + 4 - MDIO_NS - now);
    phy_write(&t, PHY_EXP_DATA, NSE_MODE_CPU | 2 | NSE_CPU);
    g_assert_false(qtest_get_irq(t.qts, 0));
    qtest_clock_step(t.qts, 4);
    g_assert_true(qtest_get_irq(t.qts, 0));
    qtest_clock_step(t.qts, 80);
    g_assert_false(qtest_get_irq(t.qts, 0));
    qtest_clock_step(t.qts, MILLISECOND - 80);
    g_assert_true(qtest_get_irq(t.qts, 0));
    qtest_clock_step(t.qts, 80);
    g_assert_false(qtest_get_irq(t.qts, 0));

    /*
     * A time that has passed comes again as the local time, of 48 bits of
     * nanoseconds, comes round: CM5.md, assumption 7
     */
    exp_write(&t, NSE_CTRL, NSE_MODE_CPU);
    t0 = phy_settime(&t, 1000, NCO_FREQ_MDIO_SEL);
    perout_load(&t, 900 * SECOND, 10, 0x3fffffff, 1, 0);
    now = time_now(&t);
    qtest_clock_step(t.qts, t0 + (1LL << 48) - 100 * SECOND + 8 - 1 - now);
    g_assert_false(qtest_get_irq(t.qts, 0));
    qtest_clock_step(t.qts, 1);
    g_assert_true(qtest_get_irq(t.qts, 0));
    qtest_clock_step(t.qts, 80);
    g_assert_false(qtest_get_irq(t.qts, 0));

    /*
     * Without a carrier, no pulses; and the clock stands still: "an external
     * timestamp then keeps returning the same stale time", say the notes. So
     * there is one, of that time.
     */
    t0 = phy_settime(&t, 3000, NCO_FREQ_MDIO_SEL);
    exp_write(&t, NSE_CTRL, NSE_MODE_CPU);
    set_link(&t, false);
    phy_gettime(&t, &time);
    qtest_clock_step(t.qts, SECOND);
    phy_gettime(&t, &time);
    g_assert_cmpuint(time, <, 3001 * SECOND);
    now = time;
    pulse(&t);
    phy_gettime(&t, &time);
    g_assert_cmpuint(time, ==, now);
    set_link(&t, true);
    qtest_clock_step(t.qts, SECOND);
    phy_gettime(&t, &time);
    g_assert_cmpuint(time, >=, now + SECOND);
    ptp_test_quit(&t);
}

/* The sum of a UDP datagram, which its checksum makes 0xffff with the rest */
static uint32_t udp_sum(const uint8_t *frame, size_t l4)
{
    uint32_t sum = 0;

    for (size_t i = l4 - 8; i < l4 + PTP_LEN; i += 2) {
        sum += lduw_be_p(frame + i);
    }
    while (sum >> 16) {
        sum = (sum & 0xffff) + (sum >> 16);
    }
    return sum % 0xffff;
}

/* The oldest transmit time stamp, and what it is of */
static uint64_t tx_timestamp(PTPTest *t, uint8_t type, uint16_t sequence)
{
    uint64_t ns, sec;

    g_assert_cmphex(exp_read(t, INTR_STATUS), ==, INTR_TX);
    exp_write(t, TS_READ_CTRL, 1);
    ns = exp_read(t, TS_REG_0) | exp_read(t, TS_REG_0 + 1) << 16;
    sec = exp_read(t, TS_REG_0 + 2) | exp_read(t, TS_REG_3) << 16;
    g_assert_cmpuint(exp_read(t, TS_INFO_0), ==, sequence);
    g_assert_cmphex(exp_read(t, TS_INFO_0 + 1), ==, type << 12 | BIT(11));
    exp_write(t, TS_READ_CTRL, 2);
    exp_write(t, TS_READ_CTRL, 0);
    return sec * SECOND + ns;
}

static void test_phy_transmit(void)
{
    uint8_t frame[256], got[256];
    int64_t t0, now;
    uint64_t time;
    size_t len;
    PTPTest t;

    cm5_init(&t, "");
    t0 = phy_settime(&t, 4000, NCO_FREQ_MDIO_SEL);
    exp_write(&t, TIME_SYNC, 1);
    exp_write(&t, TX_TS_CAPTURE, 1);
    exp_write(&t, SLICE_CTRL, BIT(0));

    /* Mode 0, a two-step Sync: as it was sent, and its time in the store */
    len = ptp_message(frame, L2_HDR, SYNC, 2, 0x1234);
    now = qtest_clock_step(t.qts, 12345);
    transmit(&t, frame, len);
    g_assert_cmpuint(peer_recv(&t, got, sizeof(got)), ==, len);
    g_assert_cmpmem(got, len, frame, len);
    g_assert_cmpuint(tx_timestamp(&t, SYNC, 0x1234), ==,
                     4000 * SECOND + (now - t0) / 8 * 8);
    g_assert_cmphex(exp_read(&t, INTR_STATUS), ==, 0);

    /* PTP 2.1 is not recognized */
    len = ptp_message(frame, L2_HDR, SYNC, 0x12, 1);
    transmit(&t, frame, len);
    peer_recv(&t, got, sizeof(got));
    g_assert_cmphex(exp_read(&t, INTR_STATUS), ==, 0);

    /*
     * Mode 1 for Pdelay_Resp: the local time, 48 bits of nanoseconds, added
     * to the correctionField, with a valid checksum; and 3 for Sync: the
     * time in the message, without one
     */
    exp_write(&t, TX_EVENT_MODE, 1 << 6 | 3 << 0);
    len = ptp_message(frame, UDP4_HDR, PDELAY_RESP, 2, 7);
    stq_be_p(frame + UDP4_HDR + 8, -0x10000LL * 1000);
    now = time_now(&t);
    transmit(&t, frame, len);
    peer_recv(&t, got, sizeof(got));
    time = 4000 * SECOND + (now - t0) / 8 * 8;
    g_assert_cmphex(ldq_be_p(got + UDP4_HDR + 8), ==, (time - 1000) << 16);
    g_assert_cmphex(udp_sum(got, UDP4_HDR), ==, udp_sum(frame, UDP4_HDR));
    g_assert_cmpuint(tx_timestamp(&t, PDELAY_RESP, 7), ==, time);

    len = ptp_message(frame, UDP6_HDR, SYNC, 2, 8);
    now = time_now(&t);
    transmit(&t, frame, len);
    peer_recv(&t, got, sizeof(got));
    time = (now - t0) / 8 * 8;
    g_assert_cmphex(lduw_be_p(got + UDP6_HDR - 2), ==, 0);
    g_assert_cmphex(lduw_be_p(got + UDP6_HDR + 34), ==, 0);
    g_assert_cmpuint(ldl_be_p(got + UDP6_HDR + 36), ==, 4000 + time / SECOND);
    g_assert_cmpuint(ldl_be_p(got + UDP6_HDR + 40), ==, time % SECOND);
    g_assert_cmpmem(got + UDP6_HDR + 44, PTP_LEN - 44,
                    frame + UDP6_HDR + 44, PTP_LEN - 44);

    /* The store has room for eight; what comes then has none */
    tx_timestamp(&t, SYNC, 8);
    for (int i = 0; i < 10; i++) {
        transmit(&t, frame, ptp_message(frame, L2_HDR, SYNC, 2, 20 + i));
        peer_recv(&t, got, sizeof(got));
    }
    for (int i = 0; i < 8; i++) {
        tx_timestamp(&t, SYNC, 20 + i);
    }
    g_assert_cmphex(exp_read(&t, INTR_STATUS), ==, 0);

    /* Without the slice, nothing */
    exp_write(&t, SLICE_CTRL, 0);
    len = ptp_message(frame, UDP6_HDR, SYNC, 2, 8);
    transmit(&t, frame, len);
    peer_recv(&t, got, sizeof(got));
    g_assert_cmpmem(got, len, frame, len);
    g_assert_cmphex(exp_read(&t, INTR_STATUS), ==, 0);
    ptp_test_quit(&t);
}

/* Receive @frame, of which the PHY made what is at @got; its length */
static size_t phy_receive(PTPTest *t, const uint8_t *frame, size_t len,
                          uint8_t *got)
{
    uint64_t desc = peer_send(t, frame, len);

    len = qtest_readl(t->qts, desc + 4) & 0x1fff;
    qtest_memread(t->qts, RX_BUF + (desc - RX_DESC) / DESC_SIZE * RX_BUF_SIZE,
                  got, len);
    return len;
}

static void test_phy_receive(void)
{
    static const size_t l4[] = { L2_HDR, UDP4_HDR, UDP6_HDR };
    uint8_t frame[256], got[256];
    int64_t t0, now;
    uint64_t time;
    size_t len;
    PTPTest t;

    cm5_init(&t, "");
    t0 = phy_settime(&t, 5000, NCO_FREQ_MDIO_SEL);
    exp_write(&t, TIME_SYNC, 1);
    /* 3 for Sync, 2 for Delay_Req, 1 for Pdelay_Req, 0 for Pdelay_Resp */
    exp_write(&t, RX_EVENT_MODE, 3 << 0 | 2 << 2 | 1 << 4);

    len = ptp_message(frame, L2_HDR, SYNC, 2, 1);
    g_assert_cmpuint(phy_receive(&t, frame, len, got), ==, len);
    g_assert_cmpmem(got, len, frame, len);
    exp_write(&t, SLICE_CTRL, BIT(8));

    /* 265 ns later than it was on the wire, after the 34-byte header */
    now = qtest_clock_step(t.qts, 777);
    time = (now + 265 - t0) / 8 * 8;
    for (int i = 0; i < ARRAY_SIZE(l4); i++) {
        size_t body = l4[i] + 34;

        len = ptp_message(frame, l4[i], SYNC, 2, 1);
        g_assert_cmpuint(phy_receive(&t, frame, len, got), ==, len + 8);
        g_assert_cmpuint(ldl_be_p(got + body), ==, 5000 + time / SECOND);
        g_assert_cmpuint(ldl_be_p(got + body + 4), ==, time % SECOND);
        g_assert_cmpmem(got + body + 8, len - body, frame + body, len - body);
        if (l4[i] == UDP4_HDR) {
            stw_be_p(frame + UDP4_HDR - 2, 0);
        }
        g_assert_cmpmem(got, body, frame, body);
    }

    len = ptp_message(frame, L2_HDR, DELAY_REQ, 2, 1);
    g_assert_cmpuint(phy_receive(&t, frame, len, got), ==, len + 8);
    g_assert_cmpuint(ldq_be_p(got + L2_HDR + 34), ==, 5000 * SECOND + time);

    len = ptp_message(frame, UDP6_HDR, PDELAY_REQ, 2, 1);
    g_assert_cmpuint(phy_receive(&t, frame, len, got), ==, len);
    g_assert_cmphex(ldq_be_p(got + UDP6_HDR + 8), ==,
                    -((5000 * SECOND + time) << 16));
    g_assert_cmphex(udp_sum(got, UDP6_HDR), ==, udp_sum(frame, UDP6_HDR));

    /* PTP 2.1, and what is not PTP, pass */
    len = ptp_message(frame, UDP4_HDR, SYNC, 0x12, 1);
    g_assert_cmpuint(phy_receive(&t, frame, len, got), ==, len);
    g_assert_cmpmem(got, len, frame, len);
    len = ptp_message(frame, L2_HDR, SYNC, 2, 1);
    stw_be_p(frame + 12, 0x88b5);
    g_assert_cmpuint(phy_receive(&t, frame, len, got), ==, len);
    g_assert_cmpmem(got, len, frame, len);
    ptp_test_quit(&t);
}

/*
 * Linux pads short frames and computes their FCS: the four bytes are not for
 * whoever gets the frame, and the MAC computes no checksum in one of these
 */
static void test_fcs(void)
{
    uint8_t frame[256], got[256];
    size_t len;
    PTPTest t;

    cm5_init(&t, "");
    len = ptp_message(frame, UDP4_HDR, SYNC, 2, 1);
    stw_be_p(frame + UDP4_HDR - 2, 0x1234);
    memset(frame + len, 0xff, 4);
    gem_writel(&t, DMACFG, gem_readl(&t, DMACFG) | DMACFG_TX_SUM);

    transmit_as(&t, frame, len + 4, TX_NO_CRC);
    g_assert_cmpuint(peer_recv(&t, got, sizeof(got)), ==, len);
    g_assert_cmpmem(got, len, frame, len);

    transmit(&t, frame, len);
    g_assert_cmpuint(peer_recv(&t, got, sizeof(got)), ==, len);
    g_assert_cmphex(lduw_be_p(got + UDP4_HDR - 2), !=, 0x1234);
    ptp_test_quit(&t);
}

/*
 * The clocks go on in another QEMU, a train of pulses too, and the time
 * stamps that nobody has read are there
 */
static void test_moving(void)
{
    uint8_t frame[256], got[256];
    int64_t phy_start, tsu_begin, edge, sent, now;
    uint64_t time;
    PTPTest src, t;

    cm5_init(&src, "");
    phy_start = phy_settime(&src, 6000, NCO_FREQ_MDIO_SEL);
    tsu_begin = time_now(&src);
    tsu_start(&src, 600, 0);
    exp_write(&src, SYNC_IN_DIVIDER, 1);
    exp_write(&src, TIME_SYNC, 1);
    exp_write(&src, TX_TS_CAPTURE, 1);
    exp_write(&src, SLICE_CTRL, BIT(0));
    perout_load(&src, 6000 * SECOND + 20 * MILLISECOND, 10, MILLISECOND / 8, 2,
                0);
    sent = time_now(&src);
    transmit(&src, frame, ptp_message(frame, L2_HDR, SYNC, 2, 77));
    peer_recv(&src, got, sizeof(got));
    /* An edge from outside, ahead of the train */
    exp_write(&src, NSE_CTRL, NSE_MODE_CPU | 2 | NSE_SYNC_IN1 | NSE_CAPTURE);
    edge = pulse(&src);
    exp_write(&src, NSE_CTRL, NSE_MODE_CPU | 2);
    now = time_now(&src);
    g_assert_cmpint(now, <, phy_start + 20 * MILLISECOND);

    ptp_test_init(&t, CM5, "-incoming defer");
    move_machine(src.qts, t.qts, now);
    ptp_test_quit(&src);

    g_assert_cmphex(exp_read(&t, INTR_STATUS), ==, INTR_HEARTBEAT | INTR_TX);
    g_assert_cmpuint(heartbeat_read(&t), ==,
                     6000 * SECOND + (edge + 32 - phy_start) / 8 * 8);
    g_assert_cmpuint(tx_timestamp(&t, SYNC, 77), ==,
                     6000 * SECOND + (sent - phy_start) / 8 * 8);
    now = time_now(&t);
    g_assert_cmpuint(tsu_time(&t), ==,
                     600 * SECOND + (now - tsu_begin) / 20 * 20);

    exp_write(&t, NSE_CTRL, NSE_MODE_CPU | 2 | NSE_SYNC_IN1 | NSE_CAPTURE);
    now = time_now(&t);
    qtest_clock_step(t.qts, phy_start + 31 * MILLISECOND + 500000 - now);
    g_assert_cmpuint(heartbeat_read(&t), ==,
                     6000 * SECOND + 31 * MILLISECOND + 40);

    /* Last, as it takes the train's mode away */
    now = phy_gettime(&t, &time);
    g_assert_cmpuint(time, ==, 6000 * SECOND + (now - phy_start) / 8 * 8);
    ptp_test_quit(&t);
}

/* The interrupt pin, for a change of the link */
static void test_phy_interrupt(void)
{
    PTPTest t;

    cm5_init(&t, "");
    qtest_irq_intercept_out_named(t.qts, PHY, "int");
    phy_read(&t, PHY_ISR);
    phy_write(&t, PHY_IMR, (uint16_t)~PHY_INT_LINK);
    set_link(&t, false);
    g_assert_true(qtest_get_irq(t.qts, 0));
    phy_write(&t, PHY_ECR, 0);
    g_assert_false(qtest_get_irq(t.qts, 0));
    g_assert_false(phy_read(&t, 1) & BIT(2));
    g_assert_cmphex(phy_read(&t, PHY_ISR), ==, PHY_INT_LINK);
    g_assert_true(qtest_get_irq(t.qts, 0));
    g_assert_cmphex(phy_read(&t, PHY_ISR), ==, 0);
    set_link(&t, true);
    g_assert_false(qtest_get_irq(t.qts, 0));
    ptp_test_quit(&t);
}

/*
 * A ptp-master on the cable, and what the guest gets of it: a Sync at its
 * time, and the answer to a Delay_Req. The master starts at 1000 s with the
 * machine and the MAC's timer at 0, and the guest hears it 250 ns later.
 */
static void test_master(void)
{
    uint8_t frame[256];
    uint64_t desc = RX_DESC, buf = RX_BUF;
    size_t len;
    PTPTest t;

    ptp_test_init(&t, PI5, "-device ptp-master,netdev=cable,transport=l2,"
                  "time=1000,domain=3 -device net-impair,netdev=cable,"
                  "direction=to-guest,delay=250");
    ring_setup(&t);
    tsu_start(&t, 0, 0);
    gem_writel(&t, RXBDCTRL, BDCTRL_TS_ALL);
    qtest_clock_step(t.qts, 1500 * MILLISECOND);

    /* An Announce, the Sync and its Follow_Up */
    g_assert_cmphex(qtest_readb(t.qts, buf + L2_HDR), ==, 11);
    desc += DESC_SIZE;
    buf += RX_BUF_SIZE;
    g_assert_cmphex(qtest_readb(t.qts, buf + L2_HDR), ==, SYNC);
    g_assert_true(qtest_readl(t.qts, desc) & RX_TS_VALID);
    /* 250 is not a multiple of the timer's 20 ns */
    g_assert_cmpuint(desc_time(&t, desc), ==, SECOND + 240);
    desc += DESC_SIZE;
    buf += RX_BUF_SIZE;
    qtest_memread(t.qts, buf, frame, L2_HDR + 44);
    g_assert_cmphex(frame[L2_HDR], ==, 8);
    g_assert_cmpuint(ldl_be_p(frame + L2_HDR + 36), ==, 1001);
    g_assert_cmpuint(ldl_be_p(frame + L2_HDR + 40), ==, 0);

    /* For another domain, no answer; then one, 3.5 ns corrected on its way */
    desc += DESC_SIZE;
    buf += RX_BUF_SIZE;
    len = ptp_message(frame, L2_HDR, DELAY_REQ, 2, 8);
    transmit(&t, frame, len);
    qtest_clock_step(t.qts, MILLISECOND);
    g_assert_false(qtest_readl(t.qts, desc) & RX_USED);
    ptp_message(frame, L2_HDR, DELAY_REQ, 2, 9);
    frame[L2_HDR + 4] = 3;
    stq_be_p(frame + L2_HDR + 8, 0x38000);
    memcpy(frame + L2_HDR + 20, "clientid\x12\x34", 10);
    transmit(&t, frame, len);
    qtest_clock_step(t.qts, MILLISECOND);
    g_assert_true(qtest_readl(t.qts, desc) & RX_USED);
    qtest_memread(t.qts, buf, frame, L2_HDR + 54);
    g_assert_cmphex(frame[L2_HDR], ==, 9);
    g_assert_cmpuint(frame[L2_HDR + 4], ==, 3);
    g_assert_cmphex(ldq_be_p(frame + L2_HDR + 8), ==, 0x38000);
    g_assert_cmpuint(lduw_be_p(frame + L2_HDR + 30), ==, 9);
    g_assert_cmpuint(ldl_be_p(frame + L2_HDR + 36), ==, 1001);
    g_assert_cmpuint(ldl_be_p(frame + L2_HDR + 40), ==, 501 * MILLISECOND);
    g_assert_cmpmem(frame + L2_HDR + 44, 10, "clientid\x12\x34", 10);
    ptp_test_quit(&t);
}

/*
 * A ptp-recorder with "ask" answers the guest's Sync with a Delay_Req 100 us
 * later, in the same domain, and writes the time of both
 */
static void test_recorder_ask(void)
{
    g_autofree char *name = NULL, *text = NULL;
    g_autofree char *args = NULL;
    uint8_t frame[256];
    size_t len;
    PTPTest t;
    int fd = g_file_open_tmp("rp1-ptp-XXXXXX", &name, NULL);

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    args = g_strdup_printf("-device ptp-recorder,netdev=cable,ask=on,file=%s",
                           name);
    ptp_test_init(&t, PI5, args);
    ring_setup(&t);
    qtest_clock_step(t.qts, MILLISECOND);

    len = ptp_message(frame, UDP4_HDR, SYNC, 2, 7);
    frame[UDP4_HDR + 4] = 5;
    memset(frame + UDP4_HDR + 34, 0, 10);
    transmit(&t, frame, len);
    qtest_clock_step(t.qts, MILLISECOND);
    g_assert_true(qtest_readl(t.qts, RX_DESC) & RX_USED);
    qtest_memread(t.qts, RX_BUF, frame, len);
    g_assert_cmphex(frame[UDP4_HDR], ==, DELAY_REQ);
    g_assert_cmpuint(frame[UDP4_HDR + 4], ==, 5);
    g_assert_cmpmem(frame + UDP4_HDR + 20, 10,
                    "\x02\x00\x00\xff\xfe\x15\x88\x02\x00\x01", 10);
    ptp_test_quit(&t);

    g_assert_true(g_file_get_contents(name, &text, NULL, NULL));
    unlink(name);
    g_assert_cmpstr(text, ==,
        "1000000 from-guest Sync 5 0000000000000000-0 7 0.000 0.000000000\n"
        "1100000 to-guest Delay_Req 5 020000fffe158802-1 0 0.000 "
        "0.000000000\n");
}

/* An error out of range is refused, and the one there was stays */
static void test_error_range(void)
{
    static const char *const clock[][2] = {
        { PHY, "clock-error-ppt" }, { "/machine/rp1/gem", "tsu-error-ppt" },
    };
    PTPTest t;

    cm5_init(&t, "");
    for (int i = 0; i < ARRAY_SIZE(clock); i++) {
        qtest_qmp_assert_success(t.qts, "{ 'execute': 'qom-set',"
            " 'arguments': { 'path': %s, 'property': %s,"
            " 'value': -1000000000 } }", clock[i][0], clock[i][1]);
        for (int sign = -1; sign <= 1; sign += 2) {
            QDict *rsp = qtest_qmp(t.qts, "{ 'execute': 'qom-set',"
                " 'arguments': { 'path': %s, 'property': %s, 'value': %d } }",
                clock[i][0], clock[i][1], sign * 1000000001);

            g_assert_true(qdict_haskey(rsp, "error"));
            qobject_unref(rsp);
            rsp = qtest_qmp(t.qts, "{ 'execute': 'qom-get',"
                " 'arguments': { 'path': %s, 'property': %s } }",
                clock[i][0], clock[i][1]);
            g_assert_cmpint(qdict_get_int(rsp, "return"), ==, -1000000000);
            qobject_unref(rsp);
        }
    }
    ptp_test_quit(&t);
}

/*
 * Two machines on one cable tell each other when a frame was on it: the time
 * by the host's clock follows the frame, after a mark. Here the test is the
 * other machine, which finds how far apart that clock and this machine's are
 * in the first frame it gets.
 */
static void test_wire_time(void)
{
    uint8_t frame[256], got[256];
    uint64_t desc;
    int64_t offset, now;
    size_t len;
    PTPTest t;

    ptp_test_init(&t, PI5, "-device wire-time,netdev=cable "
                  "-device ptp-master,netdev=cable,"
                  "transport=l2,time=1000 -device net-impair,netdev=cable,"
                  "direction=to-guest,delay=250");
    ring_setup(&t);
    tsu_start(&t, 0, 0);
    gem_writel(&t, RXBDCTRL, BDCTRL_TS_ALL);
    qtest_clock_step(t.qts, MILLISECOND);

    now = time_now(&t);
    len = ptp_message(frame, L2_HDR, SYNC, 2, 7);
    transmit(&t, frame, len);
    g_assert_cmpuint(peer_recv(&t, got, sizeof(got)), ==, len + 16);
    g_assert_cmpmem(got, len, frame, len);
    offset = now - (int64_t)ldq_be_p(got + len + 8);

    /* It left 5 us ago, and the impairment adds to that */
    memcpy(frame + len, got + len, 8);
    stq_be_p(frame + len + 8, now - 5000 - offset);
    desc = peer_send(&t, frame, len + 16);
    g_assert_cmpuint(desc_time(&t, desc), ==, (now - 5000 + 250) / 20 * 20);
    /* The mark is gone */
    g_assert_cmpuint(qtest_readl(t.qts, desc + 4) & 0x1fff, ==, len);

    /* What an instrument sends keeps its time, although QEMU is late */
    qtest_qmp_assert_success(t.qts, "{ 'execute': 'stop' }");
    qtest_clock_step(t.qts, 1500 * MILLISECOND);
    qtest_qmp_assert_success(t.qts, "{ 'execute': 'cont' }");
    qtest_clock_step(t.qts, MILLISECOND);
    desc += 2 * DESC_SIZE;
    g_assert_cmphex(qtest_readb(t.qts, RX_BUF + 2 * RX_BUF_SIZE + L2_HDR), ==,
                    SYNC);
    g_assert_cmpuint(desc_time(&t, desc), ==, SECOND + 240);
    ptp_test_quit(&t);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/rp1-ptp/phy/mdio", test_phy_mdio);
    qtest_add_func("/rp1-ptp/phy/clock", test_phy_clock);
    qtest_add_func("/rp1-ptp/phy/extts", test_phy_extts);
    qtest_add_func("/rp1-ptp/phy/perout", test_phy_perout);
    qtest_add_func("/rp1-ptp/phy/transmit", test_phy_transmit);
    qtest_add_func("/rp1-ptp/phy/receive", test_phy_receive);
    qtest_add_func("/rp1-ptp/phy/interrupt", test_phy_interrupt);

    qtest_add_func("/rp1-ptp/tsu/clock", test_tsu_clock);
    qtest_add_func("/rp1-ptp/tsu/frequency", test_tsu_frequency);
    qtest_add_func("/rp1-ptp/tsu/interrupts", test_tsu_interrupts);
    qtest_add_func("/rp1-ptp/tsu/frames", test_tsu_frames);
    qtest_add_func("/rp1-ptp/tsu/vlan", test_tsu_vlan);
    qtest_add_func("/rp1-ptp/fcs", test_fcs);
    qtest_add_func("/rp1-ptp/moving", test_moving);
    qtest_add_func("/rp1-ptp/master", test_master);
    qtest_add_func("/rp1-ptp/recorder-ask", test_recorder_ask);
    qtest_add_func("/rp1-ptp/wire-time", test_wire_time);
    qtest_add_func("/rp1-ptp/error-range", test_error_range);

    return g_test_run();
}
