/*
 * QTest for the RP1's DMA controller, and for the I2S and SPI controllers
 * that it serves, on the raspi5b machine
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * pcie2-preinit=on starts the machine with the RP1 enumerated as the Pi 5's
 * firmware leaves it, so the tests reach it without setting up PCIe.
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "libqtest.h"
#include "raspi5b-test-util.h"
#include "qobject/qdict.h"

#define MACHINE                 "-machine raspi5b,pcie2-preinit=on"

#define PCIE_CFG_INTSTAT        (RP1_PERIPH + 0x108108)
#define DMA_IRQ                 40
#define I2S_IRQ(n)              (14 + (n))
/* The peripherals as the DMA controller sees them */
#define BUS_PERIPH              0xc040000000ULL
#define BUS_NOTHING             0xc080000000ULL
#define TO_BUS(cpu_addr)        ((cpu_addr) - RP1_PERIPH + BUS_PERIPH)

/* The DMA controller */
#define DMA                     (RP1_PERIPH + 0x188000)
#define DMA_COMPVER             0x08
#define DMA_CFG                 0x10
#define DMA_CFG_ON              0x3         /* the controller and interrupts */
#define DMA_CHEN                0x18
#define CHEN_START(ch)          (0x101 << (ch))
#define CHEN_STOP(ch)           (0x100 << (ch))
#define CHEN_SUSPEND(ch)        (0x1010000 << (ch))
#define CHEN_CONTINUE(ch)       (0x1000000 << (ch))
#define DMA_CHEN_H              0x1c
#define DMA_INTSTATUS           0x30
#define DMA_RESET               0x58
#define DMA_CH(ch)              (DMA + 0x100 + 0x100 * (ch))
#define CH_SAR                  0x00
#define CH_DAR                  0x08
#define CH_BLOCK_TS             0x10
#define CH_CTL                  0x18
#define CTL_KEEP_SRC            BIT_ULL(4)
#define CTL_KEEP_DST            BIT_ULL(6)
#define CTL_WIDTHS(src, dst)    ((uint64_t)(src) << 8 | (uint64_t)(dst) << 11)
#define CTL_BURSTS(src, dst)    ((uint64_t)(src) << 14 | (uint64_t)(dst) << 18)
#define CTL_IOC                 BIT_ULL(58)
#define CTL_LAST                BIT_ULL(62)
#define CTL_VALID               BIT_ULL(63)
#define CH_CFG                  0x20
#define CFG_LIST                0xf
#define CFG_SRC_PER(n)          ((uint64_t)(n) << 4)
#define CFG_DST_PER(n)          ((uint64_t)(n) << 11)
#define CFG_MEM_TO_PER          (1ULL << 32)
#define CFG_PER_TO_MEM          (2ULL << 32)
#define CH_LLP                  0x28
#define CH_STATUS               0x30
#define CH_RESUME               0x48
#define CH_INTSTATUS_ENA        0x80
#define CH_INTSTATUS            0x88
#define CH_INTSIGNAL_ENA        0x90
#define CH_INTCLEAR             0x98
#define INT_BLOCK               BIT(0)
#define INT_DONE                BIT(1)
#define INT_SRC_DEC_ERR         BIT(5)
#define INT_DST_DEC_ERR         BIT(6)
#define INT_DST_SLV_ERR         BIT(8)
#define INT_LLI_RD_DEC_ERR      BIT(9)
#define INT_LLI_INVALID         BIT(13)
#define INT_SUSPENDED           BIT(29)
#define INT_DISABLED            BIT(30)
#define INT_ABORTED             BIT(31)
/* The handshake interfaces */
#define PER_SPI1_RX             0x0e
#define PER_SPI1_TX             0x0f
#define PER_I2S0_TX             0x20
#define PER_I2S1_RX             0x21

/* An I2S controller */
#define I2S(n)                  (RP1_PERIPH + 0xa0000 + 0x4000 * (n))
#define I2S_IER                 0x000
#define I2S_IRER                0x004
#define I2S_ITER                0x008
#define I2S_CER                 0x00c
#define I2S_CCR                 0x010
#define CCR_32_CLOCKS           0x10        /* a sample */
#define I2S_LRBR(ch)            (0x020 + 0x40 * (ch))
#define I2S_RRBR(ch)            (0x024 + 0x40 * (ch))
#define I2S_RER(ch)             (0x028 + 0x40 * (ch))
#define I2S_TER(ch)             (0x02c + 0x40 * (ch))
#define I2S_RCR(ch)             (0x030 + 0x40 * (ch))
#define I2S_TCR(ch)             (0x034 + 0x40 * (ch))
#define WLEN_16                 2
#define I2S_ISR(ch)             (0x038 + 0x40 * (ch))
#define ISR_RXDA                BIT(0)
#define ISR_RXFO                BIT(1)
#define ISR_TXFE                BIT(4)
#define ISR_TXFO                BIT(5)
#define I2S_IMR(ch)             (0x03c + 0x40 * (ch))
#define I2S_ROR(ch)             (0x040 + 0x40 * (ch))
#define I2S_TOR(ch)             (0x044 + 0x40 * (ch))
#define I2S_RFCR(ch)            (0x048 + 0x40 * (ch))
#define I2S_TFCR(ch)            (0x04c + 0x40 * (ch))
#define I2S_RXDMA               0x1c0
#define I2S_TXDMA               0x1c8
#define I2S_COMP_PARAM_2        0x1f0
#define I2S_COMP_PARAM_1        0x1f4
#define I2S_COMP_VERSION        0x1f8
#define I2S_COMP_TYPE           0x1fc
#define I2S_DMACR               0x200
#define DMACR_RX                BIT(16)
#define DMACR_TX                BIT(17)
#define I2S_FIFO_DEPTH          16

/* clk_i2s, which the audio PLL feeds */
#define CLK_I2S_CTRL            (CLOCKS + 0xb4)
#define CLK_I2S_DIV             (CLOCKS + 0xb8)
#define CLK_FROM_PLL_AUDIO      (BIT(11) | 1 << 5)

/* Where the tests have their data in RAM */
#define SRC                     0x100000
#define DST                     0x200000
#define LIST                    0x300000

#define MS                      (1000 * 1000)

static void ch_writeq(QTestState *qts, int ch, uint32_t reg, uint64_t val)
{
    qtest_writel(qts, DMA_CH(ch) + reg, val);
    qtest_writel(qts, DMA_CH(ch) + reg + 4, val >> 32);
}

static uint64_t ch_readq(QTestState *qts, int ch, uint32_t reg)
{
    return qtest_readl(qts, DMA_CH(ch) + reg) |
           (uint64_t)qtest_readl(qts, DMA_CH(ch) + reg + 4) << 32;
}

static uint32_t ch_status(QTestState *qts, int ch)
{
    return qtest_readl(qts, DMA_CH(ch) + CH_INTSTATUS);
}

static bool line_high(QTestState *qts, int n)
{
    return extract32(qtest_readl(qts, PCIE_CFG_INTSTAT + n / 32 * 4), n % 32,
                     1);
}

static uint32_t enabled_channels(QTestState *qts)
{
    return qtest_readl(qts, DMA + DMA_CHEN);
}

/* Write item @n of the list at LIST, which leads to the one after it */
static void write_lli(QTestState *qts, int n, uint64_t src, uint64_t dst,
                      uint32_t items, uint64_t ctl)
{
    uint64_t addr = LIST + 64 * n;

    qtest_writeq(qts, addr, src);
    qtest_writeq(qts, addr + 8, dst);
    qtest_writeq(qts, addr + 16, items - 1);
    qtest_writeq(qts, addr + 24, PCI_RAM + addr + 64);
    qtest_writeq(qts, addr + 32, ctl);
    qtest_writeq(qts, addr + 40, 0);
    qtest_writeq(qts, addr + 48, 0);
    qtest_writeq(qts, addr + 56, 0);
}

static void start_list(QTestState *qts, int ch, int n, uint64_t cfg)
{
    qtest_writel(qts, DMA + DMA_CFG, DMA_CFG_ON);
    ch_writeq(qts, ch, CH_CFG, CFG_LIST | cfg);
    ch_writeq(qts, ch, CH_LLP, PCI_RAM + LIST + 64 * n);
    qtest_writel(qts, DMA + DMA_CHEN, CHEN_START(ch));
}

static void fill(QTestState *qts, uint64_t addr, size_t size, uint8_t seed)
{
    g_autofree uint8_t *buf = g_malloc(size);

    for (size_t i = 0; i < size; i++) {
        buf[i] = seed + i * 7 + i / 256;
    }
    qtest_memwrite(qts, addr, buf, size);
}

static void assert_same(QTestState *qts, uint64_t a, uint64_t b, size_t size)
{
    g_autofree uint8_t *buf_a = g_malloc(size);
    g_autofree uint8_t *buf_b = g_malloc(size);

    qtest_memread(qts, a, buf_a, size);
    qtest_memread(qts, b, buf_b, size);
    g_assert_cmpmem(buf_a, size, buf_b, size);
}

static void test_dma_registers(void)
{
    QTestState *qts = qtest_init(MACHINE);

    g_assert_cmphex(qtest_readl(qts, DMA + DMA_COMPVER), ==, 0x3130322a);
    g_assert_cmphex(qtest_readl(qts, DMA + DMA_CFG), ==, 0);
    qtest_writel(qts, DMA + DMA_CFG, UINT32_MAX);
    g_assert_cmphex(qtest_readl(qts, DMA + DMA_CFG), ==, DMA_CFG_ON);

    for (int ch = 0; ch < 8; ch++) {
        ch_writeq(qts, ch, CH_SAR, 0x123456789aULL + ch);
        ch_writeq(qts, ch, CH_LLP, 0x5000000000ULL + 64 * ch);
        g_assert_cmphex(ch_readq(qts, ch, CH_SAR), ==, 0x123456789aULL + ch);
        g_assert_cmphex(ch_readq(qts, ch, CH_LLP), ==,
                        0x5000000000ULL + 64 * ch);
    }

    /* Software resets it and goes on without setting it up again */
    qtest_writel(qts, DMA + DMA_RESET, 1);
    g_assert_cmphex(qtest_readl(qts, DMA + DMA_RESET), ==, 0);
    g_assert_cmphex(ch_readq(qts, 7, CH_SAR), ==, 0);
    g_assert_cmphex(qtest_readl(qts, DMA + DMA_CFG), ==, DMA_CFG_ON);

    qtest_system_reset(qts);
    g_assert_cmphex(qtest_readl(qts, DMA + DMA_CFG), ==, 0);
    qtest_quit(qts);
}

/* One block, from the registers, and an interrupt that can be kept in */
static void test_dma_block(void)
{
    QTestState *qts = qtest_init(MACHINE);
    const int ch = 3;

    fill(qts, SRC, 4096, 1);
    qtest_writel(qts, DMA + DMA_CFG, DMA_CFG_ON);
    ch_writeq(qts, ch, CH_SAR, PCI_RAM + SRC);
    ch_writeq(qts, ch, CH_DAR, BUS_SRAM + 0x1000);
    ch_writeq(qts, ch, CH_BLOCK_TS, 4096 / 16 - 1);
    ch_writeq(qts, ch, CH_CTL, CTL_WIDTHS(4, 4));
    ch_writeq(qts, ch, CH_CFG, 0);
    qtest_writel(qts, DMA_CH(ch) + CH_INTSIGNAL_ENA, 0);
    qtest_writel(qts, DMA + DMA_CHEN, CHEN_START(ch));
    qtest_clock_step(qts, MS);

    g_assert_cmphex(enabled_channels(qts), ==, 0);
    assert_same(qts, SRC, RP1_PERIPH + 0x401000, 4096);
    g_assert_cmphex(ch_status(qts, ch), ==, INT_BLOCK | INT_DONE);
    g_assert_cmphex(qtest_readl(qts, DMA + DMA_INTSTATUS), ==, 0);
    g_assert_false(line_high(qts, DMA_IRQ));

    qtest_writel(qts, DMA_CH(ch) + CH_INTSIGNAL_ENA, INT_DONE);
    g_assert_cmphex(qtest_readl(qts, DMA + DMA_INTSTATUS), ==, BIT(ch));
    g_assert_true(line_high(qts, DMA_IRQ));
    qtest_writel(qts, DMA_CH(ch) + CH_INTCLEAR, INT_DONE);
    g_assert_false(line_high(qts, DMA_IRQ));
    g_assert_cmphex(ch_status(qts, ch), ==, INT_BLOCK);
    qtest_quit(qts);
}

/* Blocks of several widths, one of which does not fill its last item */
static void test_dma_list(void)
{
    QTestState *qts = qtest_init(MACHINE);
    const uint64_t valid = CTL_VALID;

    fill(qts, SRC, 0x3000, 2);
    qtest_memset(qts, DST, 0, 0x3000);
    write_lli(qts, 0, PCI_RAM + SRC, PCI_RAM + DST, 0x1000,
              valid | CTL_WIDTHS(0, 3) | CTL_IOC);
    write_lli(qts, 1, PCI_RAM + SRC + 0x1000, PCI_RAM + DST + 0x1000,
              0x1000 / 8, valid | CTL_WIDTHS(3, 1));
    write_lli(qts, 2, PCI_RAM + SRC + 0x2000, PCI_RAM + DST + 0x2000,
              13, valid | CTL_WIDTHS(0, 2) | CTL_LAST);
    start_list(qts, 0, 0, 0);
    qtest_clock_step(qts, MS);

    g_assert_cmphex(enabled_channels(qts), ==, 0);
    assert_same(qts, SRC, DST, 0x2000 + 13);
    g_assert_cmphex(qtest_readb(qts, DST + 0x2000 + 13), ==, 0);
    g_assert_cmphex(ch_status(qts, 0), ==, INT_BLOCK | INT_DONE);
    g_assert_true(line_high(qts, DMA_IRQ));
    for (int n = 0; n < 3; n++) {
        g_assert_false(qtest_readq(qts, LIST + 64 * n + 32) & CTL_VALID);
    }
    g_assert_cmpuint(qtest_readq(qts, LIST + 64 * 2 + 48), ==, 13);

    /* A channel can fill memory from one address */
    qtest_writel(qts, SRC, 0xcafef00d);
    write_lli(qts, 0, PCI_RAM + SRC, PCI_RAM + DST, 0x400,
              valid | CTL_WIDTHS(2, 2) | CTL_KEEP_SRC | CTL_LAST);
    start_list(qts, 0, 0, 0);
    /* The channel is into the new list at once, not where the last one ended */
    g_assert_cmphex(ch_readq(qts, 0, CH_SAR), ==, PCI_RAM + SRC);
    qtest_clock_step(qts, MS);
    g_assert_cmphex(qtest_readl(qts, DST), ==, 0xcafef00d);
    g_assert_cmphex(qtest_readl(qts, DST + 0xffc), ==, 0xcafef00d);
    qtest_quit(qts);
}

/* A ring whose items software gives back one by one, as Linux's driver does */
static void test_dma_cyclic(void)
{
    QTestState *qts = qtest_init(MACHINE);
    const uint64_t ctl = CTL_WIDTHS(2, 2) | CTL_IOC;

    fill(qts, SRC, 0x200, 3);
    for (int n = 0; n < 2; n++) {
        write_lli(qts, n, PCI_RAM + SRC + 0x100 * n, PCI_RAM + DST + 0x100 * n,
                  0x40, CTL_VALID | ctl);
    }
    qtest_writeq(qts, LIST + 64 + 24, PCI_RAM + LIST);
    start_list(qts, 5, 0, 0);
    qtest_clock_step(qts, MS);

    /* Around the ring, and there is nothing valid */
    assert_same(qts, SRC, DST, 0x200);
    g_assert_cmphex(ch_status(qts, 5), ==, INT_BLOCK | INT_LLI_INVALID);
    g_assert_cmphex(enabled_channels(qts), ==, BIT(5));

    fill(qts, SRC, 0x200, 4);
    qtest_writeq(qts, LIST + 32, CTL_VALID | ctl);
    qtest_writel(qts, DMA_CH(5) + CH_INTCLEAR, UINT32_MAX);
    qtest_clock_step(qts, MS);
    g_assert_cmphex(ch_status(qts, 5), ==, 0);
    qtest_writel(qts, DMA_CH(5) + CH_RESUME, 1);
    qtest_clock_step(qts, MS);
    assert_same(qts, SRC, DST, 0x100);
    g_assert_cmphex(qtest_readb(qts, DST + 0x100), !=,
                    qtest_readb(qts, SRC + 0x100));
    g_assert_cmphex(ch_status(qts, 5), ==, INT_BLOCK | INT_LLI_INVALID);

    qtest_writel(qts, DMA + DMA_CHEN, CHEN_STOP(5));
    g_assert_cmphex(enabled_channels(qts), ==, 0);
    g_assert_true(ch_status(qts, 5) & INT_DISABLED);
    qtest_quit(qts);
}

/* A ring that never ends leaves the rest of the machine its time */
static void test_dma_endless(void)
{
    QTestState *qts = qtest_init(MACHINE);

    /* The write back makes the item invalid: write the next one over it */
    write_lli(qts, 2, PCI_RAM + LIST, PCI_RAM + LIST + 64, 8,
              CTL_VALID | CTL_WIDTHS(3, 3));
    write_lli(qts, 0, PCI_RAM + LIST + 128, PCI_RAM + LIST + 64, 8,
              CTL_VALID | CTL_WIDTHS(3, 3));
    write_lli(qts, 1, PCI_RAM + SRC, PCI_RAM + DST, 1 << 20,
              CTL_VALID | CTL_WIDTHS(0, 0));
    start_list(qts, 0, 1, 0);
    qtest_clock_step(qts, MS / 100);
    /* Its million bytes take longer than this */
    g_assert_cmphex(enabled_channels(qts), ==, BIT(0));
    g_assert_cmpuint(qtest_readl(qts, DMA_CH(0) + CH_STATUS), >, 0);
    g_assert_cmpuint(qtest_readl(qts, DMA_CH(0) + CH_STATUS), <, 1 << 20);

    qtest_writel(qts, DMA + DMA_CHEN, CHEN_SUSPEND(0));
    g_assert_true(ch_status(qts, 0) & INT_SUSPENDED);
    qtest_writel(qts, DMA + DMA_CHEN_H, 0x101);
    g_assert_true(ch_status(qts, 0) & INT_ABORTED);
    qtest_quit(qts);
}

/* As Linux pauses a sound, stops it and plays another on the same channel */
static void test_dma_suspend(void)
{
    QTestState *qts = qtest_init(MACHINE);

    fill(qts, SRC, 0x100, 6);
    write_lli(qts, 0, PCI_RAM + SRC, PCI_RAM + DST, 1 << 20,
              CTL_VALID | CTL_LAST | CTL_WIDTHS(0, 0));
    start_list(qts, 1, 0, 0);
    qtest_writel(qts, DMA + DMA_CHEN, CHEN_SUSPEND(1));
    g_assert_cmphex(enabled_channels(qts), ==, BIT(1) | BIT(17));
    g_assert_cmphex(ch_status(qts, 1), ==, INT_SUSPENDED);
    qtest_clock_step(qts, MS);
    g_assert_cmphex(ch_status(qts, 1), ==, INT_SUSPENDED);
    qtest_writel(qts, DMA + DMA_CHEN, CHEN_STOP(1));
    g_assert_cmphex(enabled_channels(qts), ==, 0);
    /* There is nothing to suspend now */
    qtest_writel(qts, DMA + DMA_CHEN, CHEN_SUSPEND(1));
    g_assert_cmphex(enabled_channels(qts), ==, 0);

    qtest_writel(qts, DMA_CH(1) + CH_INTCLEAR, UINT32_MAX);
    write_lli(qts, 0, PCI_RAM + SRC, PCI_RAM + DST, 0x100,
              CTL_VALID | CTL_LAST | CTL_WIDTHS(0, 0));
    start_list(qts, 1, 0, 0);
    qtest_clock_step(qts, MS);
    g_assert_cmphex(ch_status(qts, 1), ==, INT_DONE);
    assert_same(qts, SRC, DST, 0x100);

    /* A channel that goes on instead */
    qtest_writel(qts, DMA_CH(1) + CH_INTCLEAR, UINT32_MAX);
    write_lli(qts, 0, PCI_RAM + SRC, PCI_RAM + DST, 1 << 20,
              CTL_VALID | CTL_LAST | CTL_WIDTHS(0, 0));
    start_list(qts, 1, 0, 0);
    qtest_writel(qts, DMA + DMA_CHEN, CHEN_SUSPEND(1));
    qtest_clock_step(qts, MS);
    g_assert_cmphex(ch_status(qts, 1), ==, INT_SUSPENDED);
    qtest_writel(qts, DMA + DMA_CHEN, CHEN_CONTINUE(1));
    qtest_clock_step(qts, MS);
    g_assert_cmphex(ch_status(qts, 1), ==, INT_SUSPENDED | INT_DONE);
    qtest_quit(qts);
}

static void test_dma_errors(void)
{
    static const struct {
        uint64_t lli, src, dst;
        uint32_t status;
    } tests[] = {
        { BUS_NOTHING, 0, 0, INT_LLI_RD_DEC_ERR },
        { PCI_RAM + LIST, BUS_NOTHING, PCI_RAM + DST, INT_SRC_DEC_ERR },
        { PCI_RAM + LIST, PCI_RAM + SRC, BUS_NOTHING, INT_DST_DEC_ERR },
    };
    QTestState *qts = qtest_init(MACHINE);

    for (int i = 0; i < ARRAY_SIZE(tests); i++) {
        write_lli(qts, 0, tests[i].src, tests[i].dst, 4,
                  CTL_VALID | CTL_LAST | CTL_WIDTHS(2, 2));
        qtest_writel(qts, DMA + DMA_CFG, DMA_CFG_ON);
        ch_writeq(qts, i, CH_CFG, CFG_LIST);
        ch_writeq(qts, i, CH_LLP, tests[i].lli);
        qtest_writel(qts, DMA + DMA_CHEN, CHEN_START(i));
        qtest_clock_step(qts, MS);
        g_assert_cmphex(ch_status(qts, i), ==, tests[i].status);
        g_assert_cmphex(enabled_channels(qts), ==, 0);
    }

    /* The controller's own registers are not for its channels */
    write_lli(qts, 0, PCI_RAM + SRC, TO_BUS(DMA + DMA_RESET), 1,
              CTL_VALID | CTL_LAST | CTL_WIDTHS(2, 2));
    qtest_writel(qts, SRC, 1);
    start_list(qts, 4, 0, 0);
    qtest_clock_step(qts, MS);
    g_assert_cmphex(ch_status(qts, 4), ==, INT_DST_SLV_ERR);
    /* A reset would have cleared what the first test left */
    g_assert_cmphex(ch_status(qts, 0), ==, tests[0].status);
    g_assert_cmphex(enabled_channels(qts), ==, 0);
    qtest_quit(qts);
}

/* A full-duplex transfer of a length that is no multiple of the bursts */
static void test_spi_dma(void)
{
    QTestState *qts = qtest_init(MACHINE);
    const int len = 1003;

    fill(qts, SRC, len, 5);
    qtest_memset(qts, DST, 0, len + 1);
    write_lli(qts, 0, TO_BUS(SPI1 + SSI_DR), PCI_RAM + DST, len,
              CTL_VALID | CTL_LAST | CTL_WIDTHS(0, 2) | CTL_BURSTS(2, 0) |
              CTL_KEEP_SRC);
    write_lli(qts, 1, PCI_RAM + SRC, TO_BUS(SPI1 + SSI_DR), len,
              CTL_VALID | CTL_LAST | CTL_WIDTHS(0, 0) | CTL_BURSTS(0, 2) |
              CTL_KEEP_DST);
    start_list(qts, 0, 0, CFG_PER_TO_MEM | CFG_SRC_PER(PER_SPI1_RX));
    start_list(qts, 1, 1, CFG_MEM_TO_PER | CFG_DST_PER(PER_SPI1_TX));

    qtest_writel(qts, SPI1 + SSI_CTRLR0, CTRLR0_DFS(8) | CTRLR0_SRL);
    qtest_writel(qts, SPI1 + SSI_BAUDR, 20);
    qtest_writel(qts, SPI1 + SSI_IMR, 0);
    qtest_writel(qts, SPI1 + SSI_DMATDLR, 32);
    qtest_writel(qts, SPI1 + SSI_DMARDLR, 7);
    qtest_writel(qts, SPI1 + SSI_DMACR, 3);
    qtest_clock_step(qts, MS);
    g_assert_cmphex(enabled_channels(qts), ==, 0x3);
    /* It may have an item ready */
    g_assert_cmpuint(qtest_readl(qts, DMA_CH(1) + CH_STATUS), <=, 1);

    /* The requests start as the controller does */
    qtest_writel(qts, SPI1 + SSI_SSIENR, 1);
    qtest_writel(qts, SPI1 + SSI_SER, 1);
    qtest_clock_step(qts, 100 * MS);
    g_assert_cmphex(enabled_channels(qts), ==, 0);
    g_assert_cmphex(ch_status(qts, 0), ==, INT_DONE);
    g_assert_cmphex(ch_status(qts, 1), ==, INT_DONE);
    assert_same(qts, SRC, DST, len);
    g_assert_cmphex(qtest_readb(qts, DST + len), ==, 0);
    qtest_quit(qts);
}

/* A bit clock of @clocks a frame at 48 kHz, as Linux makes it */
static void i2s_clock(QTestState *qts, int clocks)
{
    /* 50 MHz x 30.72, by 10 and by 3.2 for each 1000 clocks */
    qtest_writel(qts, CLOCKS + PLL_AUDIO + PLL_FBDIV_INT, 30);
    qtest_writel(qts, CLOCKS + PLL_AUDIO + PLL_FBDIV_FRAC, 12079596);
    qtest_writel(qts, CLOCKS + PLL_AUDIO + PLL_PRIM, 5 << 16 | 2 << 12);
    qtest_writel(qts, CLOCKS + PLL_AUDIO + PLL_PWR, 0x04);
    qtest_writel(qts, CLK_I2S_DIV, 3200 / clocks);
    qtest_writel(qts, CLK_I2S_CTRL, CLK_FROM_PLL_AUDIO);
}

static void test_i2s_registers(void)
{
    QTestState *qts = qtest_init(MACHINE);
    static const uint32_t params[] = {
        /* 32-bit words, FIFOs of 16; producer or consumer; channels */
        0x92407fe, 0x92407ee, 0x92402ee,
    };

    for (int n = 0; n < ARRAY_SIZE(params); n++) {
        uint64_t i2s = I2S(n);

        g_assert_cmphex(qtest_readl(qts, i2s + I2S_COMP_TYPE), ==, 0x445701a0);
        g_assert_cmphex(qtest_readl(qts, i2s + I2S_COMP_VERSION), ==,
                        0x3131312a);
        g_assert_cmphex(qtest_readl(qts, i2s + I2S_COMP_PARAM_1), ==,
                        params[n]);
        g_assert_cmphex(qtest_readl(qts, i2s + I2S_COMP_PARAM_2), ==, 0x1224);

        /* The FIFOs fill while nothing is sent, and one sample too many */
        qtest_writel(qts, i2s + I2S_TFCR(1), 3);
        qtest_writel(qts, i2s + I2S_IER, 1);
        for (int i = 0; i <= I2S_FIFO_DEPTH; i++) {
            uint32_t isr = qtest_readl(qts, i2s + I2S_ISR(1));

            g_assert_cmphex(isr, ==, i <= 3 ? ISR_TXFE : 0);
            qtest_writel(qts, i2s + I2S_LRBR(1), i);
            qtest_writel(qts, i2s + I2S_RRBR(1), i);
        }
        g_assert_cmphex(qtest_readl(qts, i2s + I2S_ISR(1)), ==, ISR_TXFO);
        g_assert_false(line_high(qts, I2S_IRQ(n)));
        qtest_writel(qts, i2s + I2S_IMR(1), 0x33 & ~ISR_TXFO);
        g_assert_true(line_high(qts, I2S_IRQ(n)));
        g_assert_cmphex(qtest_readl(qts, i2s + I2S_TOR(1)), ==, 1);
        g_assert_false(line_high(qts, I2S_IRQ(n)));

        /* Disabling the controller empties them */
        qtest_writel(qts, i2s + I2S_IER, 0);
        g_assert_cmphex(qtest_readl(qts, i2s + I2S_ISR(1)), ==, ISR_TXFE);
    }
    qtest_quit(qts);
}

/* What a controller of either role receives in @ms, in frames */
static int i2s_received(QTestState *qts, int n, int ms)
{
    int frames = 0;

    qtest_clock_step(qts, ms * MS);
    while (qtest_readl(qts, I2S(n) + I2S_ISR(0)) & ISR_RXDA) {
        qtest_readl(qts, I2S(n) + I2S_LRBR(0));
        qtest_readl(qts, I2S(n) + I2S_RRBR(0));
        frames++;
    }
    return frames;
}

static void i2s_start_receiving(QTestState *qts, int n)
{
    qtest_writel(qts, I2S(n) + I2S_RFCR(0), 0);
    qtest_writel(qts, I2S(n) + I2S_CCR, CCR_32_CLOCKS);
    qtest_writel(qts, I2S(n) + I2S_IER, 1);
    qtest_writel(qts, I2S(n) + I2S_IRER, 1);
    qtest_writel(qts, I2S(n) + I2S_CER, 1);
}

static void test_i2s_rate(void)
{
    QTestState *qts = qtest_init(MACHINE);

    /* The producer has the rate that the RP1's clocks give it */
    i2s_start_receiving(qts, 0);
    g_assert_cmpint(i2s_received(qts, 0, 10), ==, 0);
    i2s_clock(qts, 64);
    g_assert_cmpint(i2s_received(qts, 0, 10), ==, 480);
    qtest_writel(qts, CLK_I2S_DIV, 25);
    g_assert_cmpint(i2s_received(qts, 0, 10), ==, 960);
    qtest_writel(qts, I2S(0) + I2S_CER, 0);
    g_assert_cmpint(i2s_received(qts, 0, 10), ==, 0);

    /* The PLL's reference can be divided too */
    qtest_writel(qts, CLK_I2S_DIV, 50);
    qtest_writel(qts, CLOCKS + PLL_AUDIO + PLL_CS, 2);
    qtest_writel(qts, I2S(0) + I2S_CER, 1);
    g_assert_cmpint(i2s_received(qts, 0, 10), ==, 240);

    /* The codec gives the consumer its own */
    i2s_start_receiving(qts, 1);
    g_assert_cmpint(i2s_received(qts, 1, 10), ==, 480);
    g_assert_cmphex(qtest_readl(qts, I2S(1) + I2S_ISR(0)), ==, ISR_TXFE);

    /* Data that nobody fetches is lost in the end */
    qtest_clock_step(qts, 100 * MS);
    g_assert_cmphex(qtest_readl(qts, I2S(1) + I2S_ISR(0)), ==,
                    ISR_TXFE | ISR_RXDA | ISR_RXFO);
    g_assert_cmphex(qtest_readl(qts, I2S(1) + I2S_ROR(0)), ==, 1);
    g_assert_cmphex(qtest_readl(qts, I2S(1) + I2S_ISR(0)), ==,
                    ISR_TXFE | ISR_RXDA);
    qtest_quit(qts);
}

/* Set I2S0 up to play 16-bit samples that channel 0 brings, as Linux does */
static void i2s_play(QTestState *qts)
{
    i2s_clock(qts, 32);
    qtest_writel(qts, I2S(0) + I2S_CCR, 0);
    qtest_writel(qts, I2S(0) + I2S_TCR(0), WLEN_16);
    qtest_writel(qts, I2S(0) + I2S_TFCR(0), 11);
    for (int ch = 1; ch < 4; ch++) {
        qtest_writel(qts, I2S(0) + I2S_TER(ch), 0);
    }
    start_list(qts, 0, 0, CFG_MEM_TO_PER | CFG_DST_PER(PER_I2S0_TX));
    qtest_writel(qts, I2S(0) + I2S_IER, 1);
    qtest_writel(qts, I2S(0) + I2S_ITER, 1);
    qtest_writel(qts, I2S(0) + I2S_DMACR, DMACR_TX);
    qtest_writel(qts, I2S(0) + I2S_CER, 1);
}

static void i2s_write_playback(QTestState *qts, int n, int frame, int frames,
                               uint64_t ctl)
{
    write_lli(qts, n, PCI_RAM + SRC + 4 * frame, TO_BUS(I2S(0) + I2S_TXDMA),
              2 * frames, CTL_VALID | CTL_WIDTHS(1, 1) | CTL_BURSTS(1, 1) |
              CTL_KEEP_DST | ctl);
}

/* Play a ramp, and find it in the file of the host's "sound" */
static void test_i2s_playback(void)
{
    enum { FRAMES = 4800, STEP = 6 };
    g_autofree char *path = g_strdup_printf("%s/rp1-dma-%d.wav",
                                            g_get_tmp_dir(), getpid());
    g_autofree char *wav = NULL;
    const size_t header = 44;
    size_t first;
    gsize len;
    QTestState *qts;

    qts = qtest_initf(MACHINE ",audiodev=snd -audiodev "
                      "wav,id=snd,path=%s,out.frequency=48000", path);
    for (int i = 0; i < FRAMES; i++) {
        /* Left goes up, right goes down */
        qtest_writew(qts, SRC + 4 * i, STEP * (i + 1));
        qtest_writew(qts, SRC + 4 * i + 2, -STEP * (i + 1));
    }
    i2s_write_playback(qts, 0, 0, FRAMES / 2, CTL_IOC);
    i2s_write_playback(qts, 1, FRAMES / 2, FRAMES / 2, CTL_LAST);
    i2s_play(qts);

    /* The DMA follows the word clock: 48 frames a millisecond */
    qtest_clock_step(qts, 49 * MS);
    g_assert_cmphex(ch_status(qts, 0), ==, 0);
    g_assert_cmpuint(qtest_readl(qts, DMA_CH(0) + CH_STATUS), >=, 2 * 49 * 48);
    qtest_clock_step(qts, 2 * MS);
    g_assert_cmphex(ch_status(qts, 0), ==, INT_BLOCK);
    qtest_clock_step(qts, 50 * MS);
    g_assert_cmphex(ch_status(qts, 0), ==, INT_BLOCK | INT_DONE);
    qtest_clock_step(qts, 200 * MS);
    qtest_quit(qts);

    g_assert_true(g_file_get_contents(path, &wav, &len, NULL));
    unlink(path);
    for (first = header; first + 4 <= len && !ldl_le_p(wav + first);
         first += 4) {
        /* Silence */
    }
    g_assert_cmpuint(len - first, >=, 4 * FRAMES);
    for (int i = 0; i < FRAMES; i++) {
        /* QEMU's mixer rounds */
        g_assert_cmpint(abs(ldsw_le_p(wav + first + 4 * i) - STEP * (i + 1)),
                        <=, 1);
        g_assert_cmpint(abs(ldsw_le_p(wav + first + 4 * i + 2) +
                            STEP * (i + 1)), <=, 1);
    }
}

/* Four channels, whose samples share a register, by DMA into memory */
static void test_i2s_capture(void)
{
    QTestState *qts = qtest_init(MACHINE);
    const int samples = 8 * 480;

    qtest_memset(qts, DST, 0xff, 4 * samples + 4);
    write_lli(qts, 0, TO_BUS(I2S(1) + I2S_RXDMA), PCI_RAM + DST, samples,
              CTL_VALID | CTL_LAST | CTL_WIDTHS(2, 2) | CTL_BURSTS(1, 1) |
              CTL_KEEP_SRC);
    start_list(qts, 2, 0, CFG_PER_TO_MEM | CFG_SRC_PER(PER_I2S1_RX));
    for (int ch = 0; ch < 4; ch++) {
        qtest_writel(qts, I2S(1) + I2S_RFCR(ch), 3);
    }
    qtest_writel(qts, I2S(1) + I2S_DMACR, DMACR_RX);
    qtest_writel(qts, I2S(1) + I2S_IER, 1);
    qtest_writel(qts, I2S(1) + I2S_IRER, 1);

    qtest_clock_step(qts, 9 * MS);
    g_assert_cmphex(enabled_channels(qts), ==, BIT(2));
    qtest_clock_step(qts, 2 * MS);
    g_assert_cmphex(enabled_channels(qts), ==, 0);
    /* There is no sound: silence */
    g_assert_cmphex(qtest_readl(qts, DST + 4 * samples - 4), ==, 0);
    g_assert_cmphex(qtest_readl(qts, DST + 4 * samples), ==, UINT32_MAX);
    qtest_quit(qts);
}

/* In the middle of a block that I2S0 plays */
static void test_migrate(void)
{
    QTestState *src = qtest_init(MACHINE), *dst;
    uint32_t items;

    i2s_write_playback(src, 0, 0, 2400, CTL_LAST);
    i2s_play(src);
    qtest_clock_step(src, 20 * MS);
    items = qtest_readl(src, DMA_CH(0) + CH_STATUS);
    g_assert_cmpuint(items, >=, 2 * 20 * 48);
    g_assert_cmpuint(items, <, 2 * 2400);

    dst = qtest_initf("%s -incoming defer", MACHINE);
    /* The clock of a qtest does not migrate */
    qtest_clock_step(dst, 20 * MS);
    migrate(src, dst);
    qtest_quit(src);

    g_assert_cmpuint(qtest_readl(dst, DMA_CH(0) + CH_STATUS), >=, items);
    qtest_clock_step(dst, 25 * MS);
    g_assert_cmphex(enabled_channels(dst), ==, BIT(0));
    qtest_clock_step(dst, 6 * MS);
    g_assert_cmphex(enabled_channels(dst), ==, 0);
    g_assert_cmphex(ch_status(dst, 0), ==, INT_DONE);
    qtest_quit(dst);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/rp1-dma/registers", test_dma_registers);
    qtest_add_func("/rp1-dma/block", test_dma_block);
    qtest_add_func("/rp1-dma/list", test_dma_list);
    qtest_add_func("/rp1-dma/cyclic", test_dma_cyclic);
    qtest_add_func("/rp1-dma/endless", test_dma_endless);
    qtest_add_func("/rp1-dma/suspend", test_dma_suspend);
    qtest_add_func("/rp1-dma/errors", test_dma_errors);
    qtest_add_func("/rp1-dma/spi", test_spi_dma);
    qtest_add_func("/rp1-dma/i2s/registers", test_i2s_registers);
    qtest_add_func("/rp1-dma/i2s/rate", test_i2s_rate);
    qtest_add_func("/rp1-dma/i2s/playback", test_i2s_playback);
    qtest_add_func("/rp1-dma/i2s/capture", test_i2s_capture);
    qtest_add_func("/rp1-dma/migrate", test_migrate);

    return g_test_run();
}
