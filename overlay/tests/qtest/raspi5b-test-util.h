/*
 * What the QTests of the raspi5b machine have in common
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef RASPI5B_TEST_UTIL_H
#define RASPI5B_TEST_UTIL_H

#include "libqtest.h"
#include "qobject/qdict.h"

/* The RP1's peripherals: PCI 0 as the CPU sees it */
#define RP1_PERIPH              0x1f00000000ULL
/* RAM and the RP1's SRAM as the RP1's bus masters see them */
#define PCI_RAM                 0x1000000000ULL
#define BUS_SRAM                0xc020000000ULL

/* The RP1's clocks: the PLLs, and a PLL's registers */
#define CLOCKS                  (RP1_PERIPH + 0x18000)
#define PLL_SYS                 0x8000
#define PLL_AUDIO               0xc000
#define PLL_VIDEO               0x10000
#define PLL_CS                  0x00
#define PLL_PWR                 0x04
#define PLL_FBDIV_INT           0x08
#define PLL_FBDIV_FRAC          0x0c
#define PLL_PRIM                0x10
#define PLL_SEC                 0x14
#define PLL_TERN                0x18

/* The RP1's SPI controllers: DesignWare APB SSIs */
#define SPI0                    (RP1_PERIPH + 0x50000)
#define SPI1                    (RP1_PERIPH + 0x54000)
#define SPI6                    (RP1_PERIPH + 0x68000)
#define SPI8                    (RP1_PERIPH + 0x4c000)
#define SSI_CTRLR0              0x00
#define CTRLR0_TMOD(mode)       ((mode) << 8)
#define CTRLR0_SRL              BIT(11)
#define CTRLR0_DFS(bits)        (((bits) - 1) << 16)
#define SSI_CTRLR1              0x04
#define SSI_SSIENR              0x08
#define SSI_SER                 0x10
#define SSI_BAUDR               0x14
#define SSI_TXFTLR              0x18
#define SSI_RXFTLR              0x1c
#define SSI_TXFLR               0x20
#define SSI_RXFLR               0x24
#define SSI_SR                  0x28
#define SSI_IMR                 0x2c
#define SSI_RISR                0x34
#define SSI_ICR                 0x48
#define SSI_DMACR               0x4c
#define SSI_DMATDLR             0x50
#define SSI_DMARDLR             0x54
#define SSI_VERSION_ID          0x5c
#define SSI_DR                  0x60

static inline void wait_for_migration(QTestState *qts)
{
    for (;;) {
        QDict *rsp = qtest_qmp(qts, "{ 'execute': 'query-migrate' }");
        QDict *ret = qdict_get_qdict(rsp, "return");
        const char *status = qdict_get_try_str(ret, "status") ?: "none";
        bool done = !strcmp(status, "completed");

        g_assert_cmpstr(status, !=, "failed");
        qobject_unref(rsp);
        if (done) {
            return;
        }
        g_usleep(10 * 1000);
    }
}

/* Move the machine from @src to @dst, which runs with "-incoming defer" */
static inline void migrate(QTestState *src, QTestState *dst)
{
    g_autofree char *file = g_strdup_printf("%s/raspi5b-%d.mig",
                                            g_get_tmp_dir(), getpid());
    g_autofree char *out = g_strdup_printf("exec:cat > %s", file);
    g_autofree char *in = g_strdup_printf("exec:cat %s", file);

    qtest_qmp_assert_success(src, "{ 'execute': 'migrate',"
                             "  'arguments': { 'uri': %s } }", out);
    wait_for_migration(src);
    qtest_qmp_assert_success(dst, "{ 'execute': 'migrate-incoming',"
                             "  'arguments': { 'uri': %s } }", in);
    wait_for_migration(dst);
    unlink(file);
}

#endif /* RASPI5B_TEST_UTIL_H */
