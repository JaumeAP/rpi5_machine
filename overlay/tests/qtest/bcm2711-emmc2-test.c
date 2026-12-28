/*
 * QTest testcase for the BCM2711's EMMC2, the Raspberry Pi 4's SD host
 *
 * Its registers take accesses of 32 bits only, and it loses a write that
 * follows another to the same register too soon. The firmware's GPIO
 * expander switches the slot.
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/units.h"
#include "libqtest.h"

#define EMMC2_BASE              0xfe340000
#define GICD_ISPENDR(spi)       (0xff841200 + ((spi) + 32) / 32 * 4)
#define EMMC2_SPI               126

#define BLOCK                   0x04    /* size, count << 16 */
#define ARGUMENT                0x08
#define COMMAND                 0x0c    /* transfer mode, command << 16 */
#define RESPONSE                0x10
#define PRESENT_STATE           0x24
#define DATA_LINES              0x00f00000
#define HOST_CONTROL            0x28    /* host control, power << 8 */
#define DMA_ADMA32              0x10
#define POWER_ON_330            0x0f00
#define CLOCK_CONTROL           0x2c    /* clock, timeout << 16, reset << 24 */
#define CLOCK_ON                0x0005
#define CLOCK_400_KHZ           (125 << 8)
#define RESET_ALL               BIT(24)
#define STATUS                  0x30
#define STATUS_RESPONSE         BIT(0)
#define STATUS_DATA_END         BIT(1)
#define STATUS_READ_READY       BIT(5)
#define STATUS_ERROR            BIT(15)
#define STATUS_TIMEOUT          BIT(16)
#define STATUS_ENABLE           0x34
#define SIGNAL_ENABLE           0x38
#define HOST_CONTROL2           0x3c    /* << 16 */
#define SDR50                   0x00020000
#define SIGNALS_1V8             0x00080000
#define EXECUTE_TUNING          0x00400000
#define TUNED                   0x00800000
#define CAPABILITIES            0x40
#define CAPABILITIES_1          0x44
#define ADMA_ADDRESS            0x58
#define SLOT_AND_VERSION        0xfc

#define R0                      0x00
#define R2                      0x09
#define R3                      0x02
#define R1                      0x1a
#define R1B                     0x1b
#define DATA                    0x20
#define READ                    0x10
#define DMA                     0x01

#define OCR_BUSY                BIT(31)
#define OCR_HCS                 BIT(30)
#define OCR_S18                 BIT(24)
#define OCR_3V3                 0x00300000

#define MBOX_READ               0xfe00b880
#define MBOX_WRITE              0xfe00b8a0
#define MBOX_PROPERTY           8
#define VC_BUS_RAM              0xc0000000
#define FW_SUCCESS              0x80000000
#define FW_GET_GPIO_STATE       0x00030041
#define FW_SET_GPIO_STATE       0x00038041
#define FW_GET_GPIO_CONFIG      0x00030043
#define FW_SET_GPIO_CONFIG      0x00038043
#define GPIO_1V8                (128 + 4)
#define GPIO_POWER              (128 + 6)

#define MESSAGE                 0x10000
#define TABLE                   0x20000
#define BUFFER                  0x30000

static uint32_t rd(QTestState *qts, uint32_t reg)
{
    return qtest_readl(qts, EMMC2_BASE + reg);
}

/* Write, and wait long enough for another write at any clock */
static void wr(QTestState *qts, uint32_t reg, uint32_t value)
{
    qtest_writel(qts, EMMC2_BASE + reg, value);
    qtest_clock_step(qts, 10 * 1000);
}

/* One property of the firmware, its value of @n words, answered in place */
static void property(QTestState *qts, uint32_t tag, uint32_t *value, int n)
{
    qtest_writel(qts, MESSAGE, (6 + n) * 4);
    qtest_writel(qts, MESSAGE + 4, 0);
    qtest_writel(qts, MESSAGE + 8, tag);
    qtest_writel(qts, MESSAGE + 12, n * 4);
    qtest_writel(qts, MESSAGE + 16, 0);
    for (int i = 0; i < n; i++) {
        qtest_writel(qts, MESSAGE + 20 + i * 4, value[i]);
    }
    qtest_writel(qts, MESSAGE + 20 + n * 4, 0);
    qtest_writel(qts, MBOX_WRITE, VC_BUS_RAM | MESSAGE | MBOX_PROPERTY);
    g_assert_cmphex(qtest_readl(qts, MBOX_READ), ==,
                    VC_BUS_RAM | MESSAGE | MBOX_PROPERTY);
    g_assert_cmphex(qtest_readl(qts, MESSAGE + 4), ==, FW_SUCCESS);
    for (int i = 0; i < n; i++) {
        value[i] = qtest_readl(qts, MESSAGE + 20 + i * 4);
    }
}

static void line_set(QTestState *qts, uint32_t line, uint32_t level)
{
    uint32_t value[2] = { line, level };

    property(qts, FW_SET_GPIO_STATE, value, 2);
    g_assert_cmphex(value[0], ==, 0);
}

static uint32_t line_get(QTestState *qts, uint32_t line)
{
    uint32_t value[2] = { line, 0xff };

    property(qts, FW_GET_GPIO_STATE, value, 2);
    g_assert_cmphex(value[0], ==, 0);
    return value[1];
}

static void start(QTestState *qts)
{
    wr(qts, CLOCK_CONTROL, RESET_ALL);
    wr(qts, HOST_CONTROL, POWER_ON_330);
    wr(qts, CLOCK_CONTROL, 0xe0000 | CLOCK_400_KHZ | CLOCK_ON);
    wr(qts, STATUS_ENABLE, UINT32_MAX);
}

static void issue(QTestState *qts, int index, uint32_t arg, uint32_t flags,
                  uint32_t mode)
{
    wr(qts, ARGUMENT, arg);
    wr(qts, COMMAND, index << 24 | flags << 16 | mode);
}

static uint32_t command(QTestState *qts, int index, uint32_t arg,
                        uint32_t flags)
{
    issue(qts, index, arg, flags, 0);
    g_assert_cmphex(rd(qts, STATUS) & (STATUS_RESPONSE | STATUS_ERROR), ==,
                    STATUS_RESPONSE);
    wr(qts, STATUS, UINT32_MAX);
    return rd(qts, RESPONSE);
}

/* The card does not hear this command */
static void silent(QTestState *qts)
{
    issue(qts, 55, 0, R1, 0);
    g_assert_cmphex(rd(qts, STATUS) & STATUS_TIMEOUT, ==, STATUS_TIMEOUT);
    wr(qts, STATUS, UINT32_MAX);
}

/* Start the card, asking for 1.8 V; returns its answer to ACMD41 */
static uint32_t op_cond(QTestState *qts)
{
    start(qts);
    command(qts, 0, 0, R0);
    command(qts, 8, 0x1aa, R1);
    command(qts, 55, 0, R1);
    return command(qts, 41, OCR_HCS | OCR_S18 | OCR_3V3, R3);
}

static void card_select(QTestState *qts)
{
    uint32_t rca;

    command(qts, 2, 0, R2);
    rca = command(qts, 3, 0, R1) & 0xffff0000;
    command(qts, 7, rca, R1B);
}

/* Read @size bytes with ADMA2 and 32-bit descriptors into BUFFER */
static void read_dma(QTestState *qts, int index, uint32_t arg, uint32_t size)
{
    qtest_writel(qts, TABLE, size << 16 | 0x23);
    qtest_writel(qts, TABLE + 4, BUFFER);
    wr(qts, HOST_CONTROL, POWER_ON_330 | DMA_ADMA32);
    wr(qts, ADMA_ADDRESS, TABLE);
    wr(qts, BLOCK, 1 << 16 | size);
    issue(qts, index, arg, R1 | DATA, READ | DMA);
    g_assert_cmphex(rd(qts, STATUS) & (STATUS_DATA_END | STATUS_ERROR), ==,
                    STATUS_DATA_END);
    wr(qts, STATUS, UINT32_MAX);
}

static char *image_new(uint64_t size)
{
    uint8_t block[512];
    char *path;
    int fd = g_file_open_tmp("bcm2711-emmc2-XXXXXX", &path, NULL);

    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(ftruncate(fd, size), ==, 0);
    for (int i = 0; i < 8; i++) {
        memset(block, 0x50 + i, sizeof(block));
        g_assert_cmpint(pwrite(fd, block, sizeof(block), i * 512), ==, 512);
    }
    close(fd);
    return path;
}

static void check_block(QTestState *qts, uint32_t block)
{
    g_assert_cmphex(qtest_readl(qts, BUFFER), ==,
                    0x01010101 * (0x50 + block));
    g_assert_cmphex(qtest_readl(qts, BUFFER + 508), ==,
                    0x01010101 * (0x50 + block));
}

/* A 3.00 host without SDR104 whose registers are words and nothing else */
static void test_registers(void)
{
    QTestState *qts = qtest_init("-machine raspi4b");

    g_assert_cmphex(rd(qts, CAPABILITIES), ==, 0x45ee6432);
    g_assert_cmphex(rd(qts, CAPABILITIES_1), ==, 0x0000a525);
    g_assert_cmphex(extract32(rd(qts, SLOT_AND_VERSION), 16, 8), ==, 2);

    wr(qts, BLOCK, 0x00010200);
    qtest_writew(qts, EMMC2_BASE + BLOCK, 0x40);
    qtest_writeb(qts, EMMC2_BASE + BLOCK + 2, 7);
    qtest_clock_step(qts, 10 * 1000);
    g_assert_cmphex(rd(qts, BLOCK), ==, 0x00010200);
    g_assert_cmphex(qtest_readw(qts, EMMC2_BASE + BLOCK), !=, 0x0200);

    qtest_quit(qts);
}

/*
 * A second write to a register within two cycles of the card's clock is
 * lost, unless it is Clock Control; one to another register is not
 */
static void test_lost_write(void)
{
    static const struct {
        uint32_t clock;
        int64_t ns;
    } clocks[] = {
        { 0, 5000 },                            /* stopped */
        { CLOCK_400_KHZ | CLOCK_ON, 5000 },
        { 2 << 8 | CLOCK_ON, 80 },              /* 25 MHz */
        { CLOCK_ON, 20 },                       /* 100 MHz */
    };
    QTestState *qts = qtest_init("-machine raspi4b");

    for (int i = 0; i < ARRAY_SIZE(clocks); i++) {
        wr(qts, CLOCK_CONTROL, clocks[i].clock);
        qtest_writel(qts, EMMC2_BASE + ARGUMENT, 1);
        qtest_writel(qts, EMMC2_BASE + BLOCK, 0x00010040);
        qtest_clock_step(qts, clocks[i].ns - 1);
        qtest_writel(qts, EMMC2_BASE + ARGUMENT, 2);
        g_assert_cmphex(rd(qts, ARGUMENT), ==, 1);
        g_assert_cmphex(rd(qts, BLOCK), ==, 0x00010040);
        qtest_clock_step(qts, 1);
        qtest_writel(qts, EMMC2_BASE + ARGUMENT, 3);
        g_assert_cmphex(rd(qts, ARGUMENT), ==, 3);
        qtest_clock_step(qts, 10 * 1000);
        wr(qts, BLOCK, 0);
    }

    /* Clock Control is not lost, or no driver could change the clock */
    qtest_writel(qts, EMMC2_BASE + CLOCK_CONTROL, 0);
    qtest_writel(qts, EMMC2_BASE + CLOCK_CONTROL, 1);
    qtest_writel(qts, EMMC2_BASE + CLOCK_CONTROL, CLOCK_ON);
    g_assert_cmphex(rd(qts, CLOCK_CONTROL) & CLOCK_ON, ==, CLOCK_ON);

    qtest_quit(qts);
}

/* -drive if=sd is in this host's slot, whose interrupt is SPI 126 */
static void test_card(void)
{
    g_autofree char *image = image_new(1 * MiB);
    QTestState *qts = qtest_initf(
        "-machine raspi4b -drive if=sd,file=%s,format=raw", image);
    const uint32_t pending = BIT(EMMC2_SPI % 32);

    g_assert_cmphex(op_cond(qts) & (OCR_BUSY | OCR_S18), ==, OCR_BUSY);
    card_select(qts);
    read_dma(qts, 17, 3 * 512, 512);
    check_block(qts, 3);

    g_assert_cmphex(qtest_readl(qts, GICD_ISPENDR(EMMC2_SPI)) & pending, ==,
                    0);
    wr(qts, SIGNAL_ENABLE, STATUS_RESPONSE);
    issue(qts, 55, 0, R1, 0);
    g_assert_cmphex(qtest_readl(qts, GICD_ISPENDR(EMMC2_SPI)) & pending, ==,
                    pending);

    qtest_quit(qts);
    unlink(image);
}

/* The firmware's expander: states, set-up, and lines that do not exist */
static void test_expander(void)
{
    QTestState *qts = qtest_init("-machine raspi4b");
    uint32_t config[6] = { GPIO_1V8, 1, 0, 0, 0, 1 };
    uint32_t bad[2] = { 128 + 8, 1 };

    g_assert_cmphex(line_get(qts, GPIO_POWER), ==, 1);
    g_assert_cmphex(line_get(qts, GPIO_1V8), ==, 0);
    line_set(qts, GPIO_POWER, 0);
    g_assert_cmphex(line_get(qts, GPIO_POWER), ==, 0);

    property(qts, FW_SET_GPIO_CONFIG, config, 6);
    g_assert_cmphex(config[0], ==, 0);
    g_assert_cmphex(line_get(qts, GPIO_1V8), ==, 1);
    config[0] = GPIO_1V8;
    config[1] = 0;
    property(qts, FW_GET_GPIO_CONFIG, config, 5);
    g_assert_cmphex(config[0], ==, 0);
    g_assert_cmphex(config[1], ==, 1);

    property(qts, FW_SET_GPIO_STATE, bad, 2);
    g_assert_cmphex(bad[0], !=, 0);

    qtest_system_reset(qts);
    g_assert_cmphex(line_get(qts, GPIO_POWER), ==, 1);
    g_assert_cmphex(line_get(qts, GPIO_1V8), ==, 0);

    qtest_quit(qts);
}

/*
 * A card with uhs-i goes to 1.8 V and SDR50 through the firmware's lines
 * and is tuned, and only cutting its supply takes it back
 */
static void test_sdr50(void)
{
    g_autofree char *image = image_new(4 * GiB);
    QTestState *qts = qtest_initf(
        "-machine raspi4b -drive if=sd,file=%s,format=raw "
        "-global sd-card.uhs-i=on", image);

    g_assert_cmphex(op_cond(qts) & (OCR_BUSY | OCR_S18), ==,
                    OCR_BUSY | OCR_S18);
    command(qts, 11, 0, R1);
    g_assert_cmphex(rd(qts, PRESENT_STATE) & DATA_LINES, ==, 0);
    line_set(qts, GPIO_1V8, 1);
    wr(qts, HOST_CONTROL2, SIGNALS_1V8);
    g_assert_cmphex(rd(qts, PRESENT_STATE) & DATA_LINES, ==, DATA_LINES);
    card_select(qts);

    read_dma(qts, 6, 0x80fffff2, 64);
    g_assert_cmphex(qtest_readb(qts, BUFFER + 16) & 0xf, ==, 2);
    wr(qts, CLOCK_CONTROL, 0xe0000);
    wr(qts, HOST_CONTROL2, SIGNALS_1V8 | SDR50);
    wr(qts, CLOCK_CONTROL, 0xe0000 | CLOCK_ON);
    wr(qts, HOST_CONTROL2, SIGNALS_1V8 | SDR50 | EXECUTE_TUNING);
    wr(qts, BLOCK, 64);
    issue(qts, 19, 0, R1 | DATA, READ);
    g_assert_cmphex(rd(qts, STATUS) & STATUS_READ_READY, ==,
                    STATUS_READ_READY);
    wr(qts, STATUS, UINT32_MAX);
    g_assert_cmphex(rd(qts, HOST_CONTROL2), ==, SIGNALS_1V8 | SDR50 | TUNED);
    read_dma(qts, 17, 5, 512);
    check_block(qts, 5);

    line_set(qts, GPIO_1V8, 0);
    silent(qts);
    line_set(qts, GPIO_POWER, 0);
    line_set(qts, GPIO_POWER, 1);
    g_assert_cmphex(op_cond(qts) & (OCR_BUSY | OCR_S18), ==,
                    OCR_BUSY | OCR_S18);

    qtest_quit(qts);
    unlink(image);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/bcm2711-emmc2/registers", test_registers);
    qtest_add_func("/bcm2711-emmc2/lost-write", test_lost_write);
    qtest_add_func("/bcm2711-emmc2/card", test_card);
    qtest_add_func("/bcm2711-emmc2/expander", test_expander);
    qtest_add_func("/bcm2711-emmc2/sdr50", test_sdr50);

    return g_test_run();
}
