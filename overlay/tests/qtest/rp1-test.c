/*
 * QTest for the RP1 peripheral controller, on the raspi5b machine
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * pcie2-preinit=on starts the machine with the RP1 enumerated as the Pi 5's
 * firmware leaves it, so the tests reach it without setting up PCIe.
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/units.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define MACHINE                 "-machine raspi5b,pcie2-preinit=on -m 1G"

/* PCI 0 as the CPU sees it; the BARs as the firmware places them */
#define RP1_PERIPH              0x1f00000000ULL
#define RP1_SRAM                (RP1_PERIPH + 0x400000)
#define RP1_MSIX_TABLE          (RP1_PERIPH + 0x410000)
#define RP1_MSIX_PBA            (RP1_MSIX_TABLE + 0x2000)
/* RAM as the RP1 sees it */
#define PCI_RAM                 0x1000000000ULL

/* PCIe2's root complex, for the RP1's configuration space */
#define PCIE2                   0x1000120000ULL
#define PCIE_CTRL               0x4064
#define PCIE_CTRL_PERSTB        BIT(2)
#define PCIE_BAR_LO(n)          (0x402c + 8 * ((n) - 1))
#define PCIE_REMAP_LO(n)        (0x40ac + 8 * ((n) - 1))
#define PCIE_REMAP_ACCESS_EN    BIT(0)
#define PCIE_EXT_CFG_DATA       0x8000
#define PCIE_EXT_CFG_INDEX      0x9000

/* PCIE_CFG: the plain registers, and Linux's SET and CLR aliases */
#define PCIE_CFG                (RP1_PERIPH + 0x108000)
#define PCIE_CONTROL            0x004
#define MSIX_CFG(n)             (0x008 + 4 * (n))
#define MSIX_CFG_ENABLE         BIT(0)
#define MSIX_CFG_TEST           BIT(1)
#define MSIX_CFG_IACK           BIT(2)
#define MSIX_CFG_IACK_EN        BIT(3)
#define INTSTATL                0x108
#define LINUX_SET               0x800
#define LINUX_CLR               0xc00
/* The datasheet's aliases */
#define ATOMIC_XOR              0x1000
#define ATOMIC_SET              0x2000
#define ATOMIC_CLR              0x3000

#define MSIX_CAP                0xb0
#define MSG_ADDR                0x100000    /* where vectors write, in RAM */
#define MSG_DATA                0x52503100

static uint32_t cfg_readl(QTestState *qts, uint32_t reg)
{
    qtest_writel(qts, PCIE2 + PCIE_EXT_CFG_INDEX, 1 << 20);
    return qtest_readl(qts, PCIE2 + PCIE_EXT_CFG_DATA + reg);
}

static void cfg_writel(QTestState *qts, uint32_t reg, uint32_t val)
{
    qtest_writel(qts, PCIE2 + PCIE_EXT_CFG_INDEX, 1 << 20);
    qtest_writel(qts, PCIE2 + PCIE_EXT_CFG_DATA + reg, val);
}

static uint32_t pcie_cfg_readl(QTestState *qts, uint32_t reg)
{
    return qtest_readl(qts, PCIE_CFG + reg);
}

static void pcie_cfg_writel(QTestState *qts, uint32_t reg, uint32_t val)
{
    qtest_writel(qts, PCIE_CFG + reg, val);
}

/* Enable MSI-X, with vector @n writing MSG_DATA | n to its word at MSG_ADDR */
static void msix_setup(QTestState *qts, int n)
{
    uint64_t entry = RP1_MSIX_TABLE + 16 * n;

    qtest_writel(qts, entry, (uint32_t)(PCI_RAM + MSG_ADDR + 4 * n));
    qtest_writel(qts, entry + 4, PCI_RAM >> 32);
    qtest_writel(qts, entry + 8, MSG_DATA | n);
    qtest_writel(qts, entry + 12, 0);
    cfg_writel(qts, MSIX_CAP, cfg_readl(qts, MSIX_CAP) | BIT(31));
}

/* Whether vector @n has sent a message since the last call */
static bool msix_fired(QTestState *qts, int n)
{
    uint32_t data = qtest_readl(qts, MSG_ADDR + 4 * n);

    g_assert(data == 0 || data == (MSG_DATA | n));
    qtest_writel(qts, MSG_ADDR + 4 * n, 0);
    return data != 0;
}

static void set_line(QTestState *qts, int n, int level)
{
    qtest_set_irq_in(qts, "/machine/rp1", NULL, n, level);
}

/* The configuration space lspci shows on a Raspberry Pi 5 */
static void test_config(void)
{
    QTestState *qts = qtest_init(MACHINE);

    g_assert_cmphex(cfg_readl(qts, 0x00), ==, 0x00011de4);
    g_assert_cmphex(cfg_readl(qts, 0x08), ==, 0x02000002);
    /* The BARs, as the firmware sets them, all 32-bit memory */
    g_assert_cmphex(cfg_readl(qts, 0x10), ==, 0x00410000);
    g_assert_cmphex(cfg_readl(qts, 0x14), ==, 0x00000000);
    g_assert_cmphex(cfg_readl(qts, 0x18), ==, 0x00400000);
    g_assert_cmphex(cfg_readl(qts, 0x2c), ==, 0);
    g_assert_cmphex(cfg_readl(qts, 0x3c) & 0xff00, ==, 0x0100);

    /* Power management, PCI Express, MSI-X with 61 vectors, AER */
    g_assert_cmphex(cfg_readl(qts, 0x34) & 0xff, ==, 0xb0);
    g_assert_cmphex(cfg_readl(qts, 0xb0), ==, 0x003c7011);
    g_assert_cmphex(cfg_readl(qts, 0xb4), ==, 0x00000000);
    g_assert_cmphex(cfg_readl(qts, 0xb8), ==, 0x00002000);
    g_assert_cmphex(cfg_readl(qts, 0x70), ==, 0x00024010);
    g_assert_cmphex(cfg_readl(qts, 0x74), ==, 0x00008fc1);
    g_assert_cmphex(cfg_readl(qts, 0x7c), ==, 0x0040cc42);
    g_assert_cmphex(cfg_readl(qts, 0x40), ==, 0xdbc30001);
    g_assert_cmphex(cfg_readl(qts, 0x100), ==, 0x00020001);

    /* Their sizes */
    cfg_writel(qts, 0x10, UINT32_MAX);
    g_assert_cmphex(cfg_readl(qts, 0x10), ==, 0xffffc000);
    cfg_writel(qts, 0x14, UINT32_MAX);
    g_assert_cmphex(cfg_readl(qts, 0x14), ==, 0xffc00000);
    cfg_writel(qts, 0x18, UINT32_MAX);
    g_assert_cmphex(cfg_readl(qts, 0x18), ==, 0xffff0000);
    qtest_quit(qts);
}

static void test_map(void)
{
    QTestState *qts = qtest_init(MACHINE);

    g_assert_cmphex(qtest_readl(qts, RP1_PERIPH), ==, 0x20001927);
    g_assert_cmphex(qtest_readl(qts, RP1_PERIPH + 4), ==, BIT(1));
    qtest_writel(qts, RP1_PERIPH, 0);
    g_assert_cmphex(qtest_readl(qts, RP1_PERIPH + ATOMIC_SET), ==,
                    0x20001927);

    /* The first and last words of the SRAM, which has no aliases */
    qtest_writel(qts, RP1_SRAM, 0x01234567);
    qtest_writel(qts, RP1_SRAM + 0xfffc, 0x89abcdef);
    g_assert_cmphex(qtest_readl(qts, RP1_SRAM), ==, 0x01234567);
    g_assert_cmphex(qtest_readl(qts, RP1_SRAM + 0xfffc), ==, 0x89abcdef);

    /* A block without a model reads as zero */
    g_assert_cmphex(qtest_readl(qts, RP1_PERIPH + 0x10000), ==, 0);
    qtest_quit(qts);
}

static void test_pcie_cfg(void)
{
    QTestState *qts = qtest_init(MACHINE);

    g_assert_cmphex(pcie_cfg_readl(qts, PCIE_CONTROL), ==, BIT(2));
    for (int n = 0; n < 64; n++) {
        g_assert_cmphex(pcie_cfg_readl(qts, MSIX_CFG(n)), ==, 0);
    }

    /* Only the defined bits stay; IACK clears itself */
    pcie_cfg_writel(qts, MSIX_CFG(63), UINT32_MAX);
    g_assert_cmphex(pcie_cfg_readl(qts, MSIX_CFG(63)), ==, 0x0007700b);

    /* Linux's aliases, then the datasheet's */
    pcie_cfg_writel(qts, LINUX_CLR + MSIX_CFG(63), 0x00077003);
    g_assert_cmphex(pcie_cfg_readl(qts, MSIX_CFG(63)), ==, MSIX_CFG_IACK_EN);
    pcie_cfg_writel(qts, LINUX_SET + MSIX_CFG(63), MSIX_CFG_ENABLE);
    g_assert_cmphex(pcie_cfg_readl(qts, MSIX_CFG(63)), ==,
                    MSIX_CFG_IACK_EN | MSIX_CFG_ENABLE);
    pcie_cfg_writel(qts, ATOMIC_XOR + MSIX_CFG(63), 0x1009);
    g_assert_cmphex(pcie_cfg_readl(qts, MSIX_CFG(63)), ==, 0x1000);
    pcie_cfg_writel(qts, ATOMIC_SET + MSIX_CFG(63), 0x2000);
    g_assert_cmphex(pcie_cfg_readl(qts, MSIX_CFG(63)), ==, 0x3000);
    pcie_cfg_writel(qts, ATOMIC_CLR + MSIX_CFG(63), 0x1000);
    g_assert_cmphex(pcie_cfg_readl(qts, MSIX_CFG(63)), ==, 0x2000);
    qtest_quit(qts);
}

/* Every vector sends one message for each rise, and only when enabled */
static void test_msix_edge(void)
{
    QTestState *qts = qtest_init(MACHINE);

    for (int n = 0; n < 61; n++) {
        msix_setup(qts, n);
        set_line(qts, n, 1);
        g_assert_cmphex(qtest_readq(qts, PCIE_CFG + INTSTATL), ==,
                        BIT_ULL(n));
        g_assert_false(msix_fired(qts, n));
        set_line(qts, n, 0);
        pcie_cfg_writel(qts, LINUX_SET + MSIX_CFG(n), MSIX_CFG_ENABLE);
        g_assert_false(msix_fired(qts, n));

        set_line(qts, n, 1);
        g_assert_true(msix_fired(qts, n));
        set_line(qts, n, 1);
        g_assert_false(msix_fired(qts, n));
        set_line(qts, n, 0);
        g_assert_false(msix_fired(qts, n));
        set_line(qts, n, 1);
        g_assert_true(msix_fired(qts, n));
        set_line(qts, n, 0);
    }

    /* Vectors 61 to 63 have registers but no MSI-X table entry */
    pcie_cfg_writel(qts, MSIX_CFG(63), MSIX_CFG_ENABLE | MSIX_CFG_TEST);
    g_assert_cmphex(pcie_cfg_readl(qts, MSIX_CFG(63)), ==,
                    MSIX_CFG_ENABLE | MSIX_CFG_TEST);
    qtest_quit(qts);
}

/*
 * With IACK_EN a message masks the interrupt until IACK, which sends
 * another if it is still high
 */
static void test_msix_level(void)
{
    QTestState *qts = qtest_init(MACHINE);
    const int n = 25;

    msix_setup(qts, n);
    pcie_cfg_writel(qts, LINUX_SET + MSIX_CFG(n), MSIX_CFG_IACK_EN);
    pcie_cfg_writel(qts, LINUX_SET + MSIX_CFG(n), MSIX_CFG_ENABLE);

    set_line(qts, n, 1);
    g_assert_true(msix_fired(qts, n));
    set_line(qts, n, 0);
    set_line(qts, n, 1);
    g_assert_false(msix_fired(qts, n));
    pcie_cfg_writel(qts, LINUX_SET + MSIX_CFG(n), MSIX_CFG_IACK);
    g_assert_true(msix_fired(qts, n));
    pcie_cfg_writel(qts, LINUX_SET + MSIX_CFG(n), MSIX_CFG_IACK);
    g_assert_true(msix_fired(qts, n));

    /* Acknowledged while low, the next rise sends one */
    set_line(qts, n, 0);
    pcie_cfg_writel(qts, LINUX_SET + MSIX_CFG(n), MSIX_CFG_IACK);
    g_assert_false(msix_fired(qts, n));
    set_line(qts, n, 1);
    g_assert_true(msix_fired(qts, n));

    /* TEST stands in for the line */
    set_line(qts, n, 0);
    pcie_cfg_writel(qts, LINUX_SET + MSIX_CFG(n), MSIX_CFG_IACK);
    g_assert_false(msix_fired(qts, n));
    pcie_cfg_writel(qts, LINUX_SET + MSIX_CFG(n), MSIX_CFG_TEST);
    g_assert_true(msix_fired(qts, n));
    g_assert_cmphex(pcie_cfg_readl(qts, INTSTATL), ==, 0);
    qtest_quit(qts);
}

/* A vector masked in the MSI-X table is pending until it is unmasked */
static void test_msix_pending(void)
{
    QTestState *qts = qtest_init(MACHINE);
    const int n = 40;

    msix_setup(qts, n);
    qtest_writel(qts, RP1_MSIX_TABLE + 16 * n + 12, 1);
    pcie_cfg_writel(qts, LINUX_SET + MSIX_CFG(n), MSIX_CFG_ENABLE);
    set_line(qts, n, 1);
    g_assert_false(msix_fired(qts, n));
    g_assert_cmphex(qtest_readl(qts, RP1_MSIX_PBA + 4), ==, BIT(n - 32));
    qtest_writel(qts, RP1_MSIX_TABLE + 16 * n + 12, 0);
    g_assert_true(msix_fired(qts, n));
    g_assert_cmphex(qtest_readl(qts, RP1_MSIX_PBA + 4), ==, 0);
    qtest_quit(qts);
}

/* PERST# resets the RP1, a system reset enumerates it again */
static void test_reset(void)
{
    QTestState *qts = qtest_init(MACHINE);

    pcie_cfg_writel(qts, MSIX_CFG(3), MSIX_CFG_ENABLE);
    qtest_writel(qts, PCIE2 + PCIE_CTRL, 0);
    qtest_writel(qts, PCIE2 + PCIE_CTRL, PCIE_CTRL_PERSTB);
    g_assert_cmphex(cfg_readl(qts, 0x00), ==, 0x00011de4);
    g_assert_cmphex(cfg_readl(qts, 0x04) & 0xffff, ==, 0);
    g_assert_cmphex(cfg_readl(qts, 0x18), ==, 0);
    cfg_writel(qts, 0x18, 0x400000);
    cfg_writel(qts, 0x04, 0x6);
    g_assert_cmphex(pcie_cfg_readl(qts, MSIX_CFG(3)), ==, 0);

    pcie_cfg_writel(qts, MSIX_CFG(3), MSIX_CFG_ENABLE);
    qtest_system_reset(qts);
    g_assert_cmphex(qtest_readl(qts, RP1_PERIPH), ==, 0x20001927);
    g_assert_cmphex(pcie_cfg_readl(qts, MSIX_CFG(3)), ==, 0);
    qtest_quit(qts);
}

static void wait_for_migration(QTestState *qts)
{
    for (;;) {
        QDict *rsp = qtest_qmp(qts, "{ 'execute': 'query-migrate' }");
        QDict *ret = qdict_get_qdict(rsp, "return");
        const char *status = qdict_haskey(ret, "status") ?
                             qdict_get_str(ret, "status") : "none";
        bool done = !strcmp(status, "completed");

        g_assert_cmpstr(status, !=, "failed");
        qobject_unref(rsp);
        if (done) {
            return;
        }
        g_usleep(10 * 1000);
    }
}

/* A vector waiting for its IACK still waits after a migration */
static void test_migrate(void)
{
    g_autofree char *file = g_strdup_printf("%s/rp1-%d.mig", g_get_tmp_dir(),
                                            getpid());
    g_autofree char *out = g_strdup_printf("exec:cat > %s", file);
    g_autofree char *in = g_strdup_printf("exec:cat %s", file);
    QTestState *src = qtest_init(MACHINE), *dst;
    const int n = 6;

    msix_setup(src, n);
    qtest_writel(src, RP1_SRAM + 0x100, 0xfeedface);
    pcie_cfg_writel(src, MSIX_CFG(n), MSIX_CFG_ENABLE | MSIX_CFG_IACK_EN);
    set_line(src, n, 1);
    g_assert_true(msix_fired(src, n));
    qtest_qmp_assert_success(src, "{ 'execute': 'migrate',"
                             "  'arguments': { 'uri': %s } }", out);
    wait_for_migration(src);
    qtest_quit(src);

    dst = qtest_initf("%s -incoming defer", MACHINE);
    qtest_qmp_assert_success(dst, "{ 'execute': 'migrate-incoming',"
                             "  'arguments': { 'uri': %s } }", in);
    wait_for_migration(dst);
    g_assert_cmphex(qtest_readl(dst, RP1_SRAM + 0x100), ==, 0xfeedface);
    g_assert_cmphex(pcie_cfg_readl(dst, INTSTATL), ==, BIT(n));
    g_assert_false(msix_fired(dst, n));
    pcie_cfg_writel(dst, LINUX_SET + MSIX_CFG(n), MSIX_CFG_IACK);
    g_assert_true(msix_fired(dst, n));
    qtest_quit(dst);
    unlink(file);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/rp1/config", test_config);
    qtest_add_func("/rp1/map", test_map);
    qtest_add_func("/rp1/pcie-cfg", test_pcie_cfg);
    qtest_add_func("/rp1/msix/edge", test_msix_edge);
    qtest_add_func("/rp1/msix/level", test_msix_level);
    qtest_add_func("/rp1/msix/pending", test_msix_pending);
    qtest_add_func("/rp1/reset", test_reset);
    qtest_add_func("/rp1/migrate", test_migrate);

    return g_test_run();
}
