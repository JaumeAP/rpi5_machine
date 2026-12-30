/*
 * Raspberry Pi RP1 peripheral controller
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The RP1 is the chip on a Raspberry Pi 5 that has the 40-pin header, the
 * Ethernet MAC and the USB host controllers. It is a PCI Express endpoint:
 * BAR1 is its peripheral window, BAR2 its shared SRAM and BAR0 the MSI-X
 * tables. This file is the PCI function, the interrupt logic between the
 * peripherals' lines and MSI-X, the map the peripherals plug into, and the
 * RP1's own bus, which those that master it see memory through.
 *
 * Sources: the RP1 peripherals datasheet (build 2023-11-07); the drivers
 * drivers/mfd/rp1.c and drivers/misc/rp1/rp1_pci.c and the binding header
 * include/dt-bindings/mfd/rp1.h in Linux (raspberrypi/linux rpi-6.18.y),
 * for the map's undocumented blocks, SYSINFO and the PCI IDs; and the
 * configuration space lspci shows on a Raspberry Pi 5
 * (raspberrypi/linux issue 7046).
 *
 * The INTx pin the header reports is not driven: the datasheet gives the
 * peripherals no path to it.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/registerfields.h"
#include "hw/misc/rp1.h"
#include "hw/misc/rp1_atomic.h"
#include "hw/misc/unimp.h"
#include "hw/pci/msix.h"
#include "hw/pci/pcie.h"
#include "migration/vmstate.h"
#include "trace.h"

#define RP1_PCI_VENDOR_ID       0x1de4
#define RP1_PCI_DEVICE_ID       0x0001
#define RP1_PCI_REVISION        2           /* C0 */

/* Capabilities, where lspci shows them */
#define RP1_CAP_PM              0x40
#define RP1_CAP_EXP             0x70
#define RP1_CAP_MSIX            0xb0
#define RP1_CAP_AER             0x100
#define RP1_MSIX_PBA            0x2000

/* Below the placeholders of create_unimplemented_device()'s priority */
#define RP1_PLACEHOLDER_PRIORITY    -1000

/* SYSINFO: not in the datasheet; Linux checks the ID and logs the platform */
REG32(SYSINFO_CHIP_ID,          0x00)
#define RP1_C0_CHIP_ID          0x20001927
REG32(SYSINFO_PLATFORM,         0x04)
    FIELD(SYSINFO_PLATFORM, FPGA, 0, 1)
    FIELD(SYSINFO_PLATFORM, ASIC, 1, 1)

/* PCIE_CFG: datasheet, section 6.1 */
REG32(PCIE_CONTROL,             0x004)
    FIELD(PCIE_CONTROL, APP_LTSSM_ENABLE, 2, 1)
#define PCIE_CONTROL_WMASK      0x3f7
REG32(MSIX_CFG_0,               0x008)
    FIELD(MSIX_CFG, ENABLE, 0, 1)
    FIELD(MSIX_CFG, TEST, 1, 1)
    FIELD(MSIX_CFG, IACK, 2, 1)
    FIELD(MSIX_CFG, IACK_EN, 3, 1)
    FIELD(MSIX_CFG, TC, 12, 3)
    FIELD(MSIX_CFG, FUNC, 16, 3)
REG32(MSIX_CFG_63,              0x104)
REG32(INTSTATL,                 0x108)
REG32(INTSTATH,                 0x10c)

#define MSIX_CFG_WMASK          (R_MSIX_CFG_ENABLE_MASK | \
                                 R_MSIX_CFG_TEST_MASK | \
                                 R_MSIX_CFG_IACK_EN_MASK | \
                                 R_MSIX_CFG_TC_MASK | R_MSIX_CFG_FUNC_MASK)

/* The RP1's 40-bit bus: datasheet, section 2.3 */
#define RP1_BUS_SIZE            (1 * TiB)
#define RP1_BUS_PCIE_SIZE       (512 * GiB)     /* outbound, unchanged */
#define RP1_BUS_SRAM_BASE       0xc020000000ULL
#define RP1_BUS_PERIPH_BASE     0xc040000000ULL

/* The DMA controller, DW_axi_dmac v1.02a-lp02: datasheet, chapter 9 */
#define RP1_DMAC_VERSION        0x3130322a      /* "102*" */

/* The SPI controllers, DW_apb_ssi v4.02a: datasheet, section 3.6 */
#define RP1_SPI_VERSION         0x3430322a      /* "402*" */
/* Unverified (PLAN.md P34): the depth, which Linux finds out by itself */
#define RP1_SPI_FIFO_DEPTH      64
#define RP1_SPI_MAX_CS          4

/*
 * The Ethernet MAC's "Cadence GEM rev", as Linux logs it on a Raspberry
 * Pi 5, and its PHY: a BCM54213PE at the MDIO address the device tree gives
 */
#define RP1_GEM_REVISION        0x00070109
#define RP1_GEM_PHY_ADDR        1
#define RP1_GEM_PHY_ID          0x600d84a2

/* The I2C controllers, DW_apb_i2c v2.02: datasheet, section 3.5.1 */
#define RP1_I2C_VERSION         0x3230322a      /* "202*" */
#define RP1_I2C_FIFO_DEPTH      32

/*
 * Each USB host controller: datasheet, chapter 5. Its ports are those of a
 * USB 3.0 socket and of a USB 2.0 one.
 */
#define RP1_USB_INTRS           4
#define RP1_USB_SLOTS           64
#define RP1_USB2_PORTS          2
#define RP1_USB3_PORTS          1

/*
 * The blocks of BAR1 without a model, which log their accesses under
 * -d unimp: names from the datasheet's table 2, "tbman" from Linux
 */
static const struct {
    const char *name;
    uint32_t base;
    uint32_t size;
} rp1_unimp[] = {
    { "rp1.tbman",             0x004000, RP1_BLOCK_SIZE },
    { "rp1.otp",               0x00c000, RP1_BLOCK_SIZE },
    { "rp1.power",             0x010000, RP1_BLOCK_SIZE },
    { "rp1.resets",            0x014000, RP1_BLOCK_SIZE },
    { "rp1.spi4",              RP1_SPI4_BASE, RP1_BLOCK_SIZE },
    { "rp1.spi7",              RP1_SPI7_BASE, RP1_BLOCK_SIZE },
    { "rp1.audio-in",          0x090000, RP1_BLOCK_SIZE },
    { "rp1.audio-out",         0x094000, RP1_BLOCK_SIZE },
    { "rp1.timer",             0x0ac000, RP1_BLOCK_SIZE },
    { "rp1.busfabric-monitor", 0x0c0000, RP1_BLOCK_SIZE },
    { "rp1.busfabric-axishim", 0x0c4000, RP1_BLOCK_SIZE },
    { "rp1.pads-eth",          0x0fc000, RP1_BLOCK_SIZE },
    { "rp1.mipi0",             0x110000, 6 * RP1_BLOCK_SIZE },
    { "rp1.mipi1",             0x128000, 6 * RP1_BLOCK_SIZE },
    { "rp1.video-out-cfg",     0x140000, RP1_BLOCK_SIZE },
    { "rp1.video-out-vec",     0x144000, RP1_BLOCK_SIZE },
    { "rp1.video-out-dpi",     0x148000, RP1_BLOCK_SIZE },
    { "rp1.xosc",              0x150000, RP1_BLOCK_SIZE },
    { "rp1.watchdog",          0x154000, RP1_BLOCK_SIZE },
    { "rp1.usbhost0-cfg",      0x160000, RP1_BLOCK_SIZE },
    { "rp1.usbhost1-cfg",      0x164000, RP1_BLOCK_SIZE },
    { "rp1.rosc0",             0x168000, RP1_BLOCK_SIZE },
    { "rp1.rosc1",             0x16c000, RP1_BLOCK_SIZE },
    { "rp1.vbusctrl",          0x170000, RP1_BLOCK_SIZE },
    /*
     * Under the models, whose DWC3 has no device-mode registers: Linux
     * resets that side in DCTL, and waits for the bit to read as 0
     */
    { "rp1.usbhost0",          RP1_USB_BASE(0), 1 * MiB },
    { "rp1.usbhost1",          RP1_USB_BASE(1), 1 * MiB },
};

#define RP1_SPI_INFO(n, base, irq, num_cs, dma_rx) \
    [n] = { base, irq, num_cs, dma_rx },
const RP1SPIInfo rp1_spi_info[RP1_NUM_SPI] = {
    RP1_SPI_CONTROLLERS(RP1_SPI_INFO)
};
#undef RP1_SPI_INFO

/*
 * The header's pin for each chip select of the controllers on the header,
 * and the pin's function (datasheet, tables in sections 3.1 and 3.6.1).
 * Those of SPI6 and SPI8 are on banks 1 and 2, whose functions are not
 * documented, so they have none here.
 */
typedef struct RP1SPIPin {
    uint8_t pin;
    uint8_t func;
} RP1SPIPin;

static const RP1SPIPin rp1_spi0_cs[] = {
    { 8, 0 }, { 7, 0 }, { 3, 0 }, { 2, 0 },
};
static const RP1SPIPin rp1_spi1_cs[] = { { 18, 0 }, { 17, 0 }, { 16, 0 } };
static const RP1SPIPin rp1_spi2_cs[] = { { 0, 8 }, { 24, 8 } };
static const RP1SPIPin rp1_spi3_cs[] = { { 4, 8 }, { 25, 8 } };
static const RP1SPIPin rp1_spi5_cs[] = { { 12, 8 }, { 26, 8 } };

/* One pin for each chip select the controller has */
QEMU_BUILD_BUG_ON(ARRAY_SIZE(rp1_spi0_cs) != RP1_SPI0_NUM_CS);
QEMU_BUILD_BUG_ON(ARRAY_SIZE(rp1_spi1_cs) != RP1_SPI1_NUM_CS);
QEMU_BUILD_BUG_ON(ARRAY_SIZE(rp1_spi2_cs) != RP1_SPI2_NUM_CS);
QEMU_BUILD_BUG_ON(ARRAY_SIZE(rp1_spi3_cs) != RP1_SPI3_NUM_CS);
QEMU_BUILD_BUG_ON(ARRAY_SIZE(rp1_spi5_cs) != RP1_SPI5_NUM_CS);

/* NULL: not on the header */
static const RP1SPIPin *const rp1_spi_cs[RP1_NUM_SPI] = {
    [0] = rp1_spi0_cs,
    [1] = rp1_spi1_cs,
    [2] = rp1_spi2_cs,
    [3] = rp1_spi3_cs,
    [5] = rp1_spi5_cs,
};

/* Whether the controller's chip selects are at pins of the header */
static bool rp1_spi_on_header(int i)
{
    return rp1_spi_cs[i] != NULL;
}

/*
 * Section 6.2: a vector's message goes out as its interrupt rises. With
 * IACK_EN that also masks the interrupt, until software writes IACK: if
 * the interrupt is still high then, unmasking it is another rise.
 */
static void rp1_update_vector(RP1State *s, unsigned n)
{
    uint32_t cfg = s->msix_cfg[n];
    bool level = extract64(s->lines, n, 1) || FIELD_EX32(cfg, MSIX_CFG, TEST);
    bool asserted;

    if (!FIELD_EX32(cfg, MSIX_CFG, IACK_EN)) {
        s->masked = deposit64(s->masked, n, 1, 0);
    }
    asserted = level && FIELD_EX32(cfg, MSIX_CFG, ENABLE) &&
               !extract64(s->masked, n, 1);

    if (asserted && !extract64(s->asserted, n, 1)) {
        trace_rp1_msix(n);
        if (n < RP1_NUM_IRQS) {
            msix_notify(PCI_DEVICE(s), n);
        }
        if (FIELD_EX32(cfg, MSIX_CFG, IACK_EN)) {
            s->masked = deposit64(s->masked, n, 1, 1);
            asserted = false;
        }
    }
    s->asserted = deposit64(s->asserted, n, 1, asserted);
}

static void rp1_set_irq(void *opaque, int n, int level)
{
    RP1State *s = RP1(opaque);

    s->lines = deposit64(s->lines, n, 1, !!level);
    rp1_update_vector(s, n);
}

/* The line of chip select @n % RP1_SPI_MAX_CS of a controller has changed */
static void rp1_set_spi_cs(void *opaque, int n, int level)
{
    RP1State *s = RP1(opaque);
    DWAPBSSIState *spi = &s->spi[n / RP1_SPI_MAX_CS];
    DeviceState *dev = ssi_get_cs(spi->bus, n % RP1_SPI_MAX_CS);

    /* Some devices have no chip select */
    if (dev && object_property_find(OBJECT(dev), SSI_GPIO_CS "[0]")) {
        qemu_set_irq(qdev_get_gpio_in_named(dev, SSI_GPIO_CS, 0), level);
    }
}

static uint64_t rp1_sysinfo_read(void *opaque, hwaddr offset, unsigned size)
{
    switch (rp1_atomic_reg(offset)) {
    case A_SYSINFO_CHIP_ID:
        return RP1_C0_CHIP_ID;
    case A_SYSINFO_PLATFORM:
        return R_SYSINFO_PLATFORM_ASIC_MASK;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unknown register 0x%04" HWADDR_PRIx
                      "\n", __func__, offset);
        return 0;
    }
}

static void rp1_sysinfo_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    qemu_log_mask(LOG_GUEST_ERROR, "%s: write to read-only register 0x%04"
                  HWADDR_PRIx "\n", __func__, offset);
}

static const MemoryRegionOps rp1_sysinfo_ops = {
    .read = rp1_sysinfo_read,
    .write = rp1_sysinfo_write,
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

/*
 * Linux reaches this block's SET and CLR aliases at 0x800 and 0xc00, not
 * the 0x2000 and 0x3000 of the datasheet's section 2.4, whose table 2
 * lists the block as having them too: decode both.
 * Unverified (PLAN.md P30): that both work, and the XOR alias at 0x400.
 */
static RP1Atomic rp1_pcie_cfg_op(hwaddr offset)
{
    RP1Atomic op = rp1_atomic_op(offset);

    return op == RP1_ATOMIC_RW ? extract64(offset, 10, 2) : op;
}

/* The registers that are only storage, in rp1_regfile.h */
static const RP1Reg *rp1_reg_find(const RP1Reg *regs, unsigned num,
                                  hwaddr offset)
{
    for (unsigned i = 0; i < num; i++) {
        if (regs[i].offset == offset) {
            return &regs[i];
        }
    }
    return NULL;
}

static uint32_t rp1_regfile_read(const RP1Reg *regs, unsigned num,
                                 const uint32_t *values, hwaddr offset)
{
    const RP1Reg *r = rp1_reg_find(regs, num, offset);

    if (!r) {
        qemu_log_mask(LOG_UNIMP, "rp1: unmodelled register 0x%03" HWADDR_PRIx
                      "\n", offset);
        return 0;
    }
    return values[r - regs];
}

static void rp1_regfile_write(const RP1Reg *regs, unsigned num,
                              uint32_t *values, hwaddr offset, RP1Atomic op,
                              uint32_t value)
{
    const RP1Reg *r = rp1_reg_find(regs, num, offset);
    uint32_t *v;

    if (!r) {
        qemu_log_mask(LOG_UNIMP, "rp1: unmodelled register 0x%03" HWADDR_PRIx
                      "\n", offset);
        return;
    }
    v = &values[r - regs];
    *v = (*v & ~r->wmask) | (rp1_atomic_apply(op, *v, value) & r->wmask);
}

static void rp1_regfile_reset(const RP1Reg *regs, unsigned num,
                              uint32_t *values)
{
    for (unsigned i = 0; i < num; i++) {
        values[i] = regs[i].reset;
    }
}

#define RP1_REGFILE_OPS(name, NAME)                                          \
    static uint64_t rp1_##name##_read(void *opaque, hwaddr offset,           \
                                      unsigned size)                         \
    {                                                                        \
        RP1State *s = RP1(opaque);                                           \
                                                                             \
        return rp1_regfile_read(rp1_##name##_regs, RP1_NUM_##NAME##_REGS,    \
                                s->name, rp1_atomic_reg(offset));            \
    }                                                                        \
    static void rp1_##name##_write(void *opaque, hwaddr offset,              \
                                   uint64_t value, unsigned size)            \
    {                                                                        \
        RP1State *s = RP1(opaque);                                           \
                                                                             \
        rp1_regfile_write(rp1_##name##_regs, RP1_NUM_##NAME##_REGS, s->name, \
                          rp1_atomic_reg(offset), rp1_atomic_op(offset),     \
                          value);                                            \
    }                                                                        \
    static const MemoryRegionOps rp1_##name##_ops = {                        \
        .read = rp1_##name##_read,                                           \
        .write = rp1_##name##_write,                                         \
        .endianness = DEVICE_LITTLE_ENDIAN,                                  \
        .valid = { .min_access_size = 4, .max_access_size = 4 },             \
    };

RP1_REGFILE_OPS(ticks, TICKS)
RP1_REGFILE_OPS(dma_tick, DMA_TICK)
RP1_REGFILE_OPS(eth_cfg, ETH_CFG)

static uint64_t rp1_pcie_cfg_read(void *opaque, hwaddr offset, unsigned size)
{
    RP1State *s = RP1(opaque);
    hwaddr reg = offset % 0x400;
    uint32_t value = 0;

    switch (reg) {
    case A_PCIE_CONTROL:
        value = s->control;
        break;
    case A_MSIX_CFG_0 ... A_MSIX_CFG_63:
        value = s->msix_cfg[(reg - A_MSIX_CFG_0) / 4];
        break;
    case A_INTSTATL:
        /* Unverified (PLAN.md P30): that TEST does not show */
        value = s->lines;
        break;
    case A_INTSTATH:
        value = s->lines >> 32;
        break;
    default:
        value = rp1_regfile_read(rp1_pcie_ext_regs, RP1_NUM_PCIE_EXT_REGS,
                                 s->pcie_ext, reg);
        break;
    }

    trace_rp1_pcie_cfg_read(reg, value);
    return value;
}

static void rp1_pcie_cfg_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size)
{
    RP1State *s = RP1(opaque);
    RP1Atomic op = rp1_pcie_cfg_op(offset);
    hwaddr reg = offset % 0x400;
    unsigned n;

    trace_rp1_pcie_cfg_write(reg, op, value);

    switch (reg) {
    case A_PCIE_CONTROL:
        s->control = rp1_atomic_apply(op, s->control, value) &
                     PCIE_CONTROL_WMASK;
        break;
    case A_MSIX_CFG_0 ... A_MSIX_CFG_63:
        n = (reg - A_MSIX_CFG_0) / 4;
        value = rp1_atomic_apply(op, s->msix_cfg[n], value);
        s->msix_cfg[n] = value & MSIX_CFG_WMASK;
        if (FIELD_EX32(value, MSIX_CFG, IACK)) {
            s->masked = deposit64(s->masked, n, 1, 0);
        }
        rp1_update_vector(s, n);
        break;
    case A_INTSTATL:
    case A_INTSTATH:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: write to read-only register 0x%03"
                      HWADDR_PRIx "\n", __func__, reg);
        break;
    default:
        rp1_regfile_write(rp1_pcie_ext_regs, RP1_NUM_PCIE_EXT_REGS,
                          s->pcie_ext, reg, op, value);
        break;
    }
}

static const MemoryRegionOps rp1_pcie_cfg_ops = {
    .read = rp1_pcie_cfg_read,
    .write = rp1_pcie_cfg_write,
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

/* Map region @n of the peripheral @sbd at @base in BAR1 */
static void rp1_map(RP1State *s, SysBusDevice *sbd, int n, hwaddr base)
{
    memory_region_add_subregion(&s->periph, base,
                                sysbus_mmio_get_region(sbd, n));
}

/* Realize a peripheral of the RP1's bus, which resets with the RP1 */
static bool rp1_realize_child(RP1State *s, SysBusDevice *sbd, Error **errp)
{
    return qdev_realize(DEVICE(sbd), &s->bus, errp);
}

/*
 * Connect the requests of @dev to interfaces @rx, which moves what it
 * receives, and @rx + 1, which gives it what to transmit
 */
static void rp1_connect_dma(RP1State *s, DeviceState *dev, unsigned rx)
{
    static const char *const lines[DW_DMA_NUM_REQ_LINES] = {
        [DW_DMA_REQ_BURST] = DW_AXI_DMAC_BURST_REQ,
        [DW_DMA_REQ_SINGLE] = DW_AXI_DMAC_SINGLE_REQ,
    };
    DeviceState *dmac = DEVICE(&s->dmac);

    for (int i = 0; i < DW_DMA_NUM_REQ_LINES; i++) {
        qdev_connect_gpio_out_named(dev, "dma-rx", i,
            qdev_get_gpio_in_named(dmac, lines[i], rx));
        qdev_connect_gpio_out_named(dev, "dma-tx", i,
            qdev_get_gpio_in_named(dmac, lines[i], rx + 1));
    }
}

static bool rp1_realize_peripherals(RP1State *s, Error **errp)
{
    DeviceState *dev = DEVICE(s);
    SysBusDevice *sbd;

    sbd = SYS_BUS_DEVICE(&s->clocks);
    if (!rp1_realize_child(s, sbd, errp)) {
        return false;
    }
    rp1_map(s, sbd, 0, RP1_CLOCKS_BASE);

    sbd = SYS_BUS_DEVICE(&s->gpio);
    if (!rp1_realize_child(s, sbd, errp)) {
        return false;
    }
    rp1_map(s, sbd, 0, RP1_IO_BANK_BASE);
    rp1_map(s, sbd, 1, RP1_SYS_RIO_BASE);
    rp1_map(s, sbd, 2, RP1_PADS_BASE);
    for (int i = 0; i < RP1_GPIO_NUM_BANKS; i++) {
        sysbus_connect_irq(sbd, i, qdev_get_gpio_in(dev, RP1_INT_IO_BANK0 + i));
    }

    sbd = SYS_BUS_DEVICE(&s->pio);
    object_property_set_link(OBJECT(sbd), "gpio", OBJECT(&s->gpio),
                             &error_abort);
    if (!rp1_realize_child(s, sbd, errp)) {
        return false;
    }
    rp1_map(s, sbd, 0, RP1_PIO_BASE);
    for (int i = 0; i < RP1_PIO_NUM_IRQS; i++) {
        sysbus_connect_irq(sbd, i, qdev_get_gpio_in(dev, RP1_INT_PIO_0 + i));
    }

    sbd = SYS_BUS_DEVICE(&s->firmware);
    object_property_set_link(OBJECT(sbd), "pio", OBJECT(&s->pio),
                             &error_abort);
    object_property_set_link(OBJECT(sbd), "periph", OBJECT(&s->periph),
                             &error_abort);
    object_property_set_link(OBJECT(sbd), "sram", OBJECT(&s->sram),
                             &error_abort);
    if (!rp1_realize_child(s, sbd, errp)) {
        return false;
    }
    rp1_map(s, sbd, 0, RP1_SYSCFG_BASE);
    sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(dev, RP1_INT_SYSCFG));

    for (int i = 0; i < RP1_NUM_UARTS; i++) {
        sbd = SYS_BUS_DEVICE(&s->uart[i]);
        qdev_prop_set_bit(DEVICE(sbd), "r1p5", true);
        if (!rp1_realize_child(s, sbd, errp)) {
            return false;
        }
        rp1_map(s, sbd, 0, RP1_UART_BASE(i));
        sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(dev, RP1_UART_IRQ(i)));
    }

    for (int i = 0; i < RP1_NUM_I2C; i++) {
        g_autofree char *name = g_strdup_printf("rp1-i2c%d", i);

        sbd = SYS_BUS_DEVICE(&s->i2c[i]);
        qdev_prop_set_string(DEVICE(sbd), "bus-name", name);
        qdev_prop_set_uint8(DEVICE(sbd), "fifo-depth", RP1_I2C_FIFO_DEPTH);
        qdev_prop_set_uint32(DEVICE(sbd), "component-version",
                             RP1_I2C_VERSION);
        qdev_prop_set_bit(DEVICE(sbd), "high-speed", false);
        if (!rp1_realize_child(s, sbd, errp)) {
            return false;
        }
        rp1_map(s, sbd, 0, RP1_I2C_BASE(i));
        sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(dev, RP1_INT_I2C0 + i));
    }

    for (int i = 0; i < RP1_NUM_SPI; i++) {
        g_autofree char *name = g_strdup_printf("rp1-spi%d", i);

        if (!rp1_spi_info[i].num_cs) {
            continue;
        }
        sbd = SYS_BUS_DEVICE(&s->spi[i]);
        qdev_prop_set_string(DEVICE(sbd), "bus-name", name);
        qdev_prop_set_uint16(DEVICE(sbd), "fifo-depth", RP1_SPI_FIFO_DEPTH);
        qdev_prop_set_uint8(DEVICE(sbd), "num-cs", rp1_spi_info[i].num_cs);
        qdev_prop_set_uint32(DEVICE(sbd), "component-version",
                             RP1_SPI_VERSION);
        if (!rp1_realize_child(s, sbd, errp)) {
            return false;
        }
        rp1_map(s, sbd, 0, rp1_spi_info[i].base);
        sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(dev, rp1_spi_info[i].irq));

        for (int cs = 0; cs < rp1_spi_info[i].num_cs; cs++) {
            qemu_irq select = qdev_get_gpio_in_named(dev, "spi-cs",
                                                     i * RP1_SPI_MAX_CS + cs);

            if (rp1_spi_on_header(i)) {
                unsigned pin = rp1_spi_cs[i][cs].pin;

                /* Linux drives these pins itself, as GPIOs */
                qdev_connect_gpio_out(DEVICE(&s->gpio), pin, select);
                select = qdev_get_gpio_in_named(DEVICE(&s->gpio), "func-out",
                    RP1_GPIO_FUNC_OUT(pin, rp1_spi_cs[i][cs].func));
            }
            qdev_connect_gpio_out_named(DEVICE(sbd), "cs", cs, select);
        }
        rp1_connect_dma(s, DEVICE(sbd), rp1_spi_info[i].dma_rx);
    }

    sbd = SYS_BUS_DEVICE(&s->adc);
    if (!rp1_realize_child(s, sbd, errp)) {
        return false;
    }
    rp1_map(s, sbd, 0, RP1_ADC_BASE);
    sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(dev, RP1_INT_ADC_FIFO));

    for (int i = 0; i < RP1_NUM_PWM; i++) {
        sbd = SYS_BUS_DEVICE(&s->pwm[i]);
        if (!rp1_realize_child(s, sbd, errp)) {
            return false;
        }
        rp1_map(s, sbd, 0, RP1_PWM_BASE(i));
        sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(dev,
            i ? RP1_INT_PWM1 : RP1_INT_PWM0));
    }

    for (int i = 0; i < RP1_NUM_SDIO; i++) {
        g_autofree char *name = g_strdup_printf("rp1-sdio%d", i);

        sbd = SYS_BUS_DEVICE(&s->sdio[i]);
        qdev_prop_set_string(DEVICE(sbd), "bus-name", name);
        object_property_set_link(OBJECT(&s->sdio[i].sdhci), "dma",
                                 OBJECT(&s->dma), &error_abort);
        if (!rp1_realize_child(s, sbd, errp)) {
            return false;
        }
        rp1_map(s, sbd, 0, RP1_SDIO_BASE(i));
        rp1_map(s, sbd, 1, RP1_SDIO_CFG_BASE(i));
        sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(dev, RP1_INT_SDIO0 + i));
    }

    /*
     * One queue: the device tree gives the MAC one interrupt, and Linux
     * wants one for each queue. The board has given it its -nic.
     * Unverified (PLAN.md P33): its design configuration registers.
     */
    sbd = SYS_BUS_DEVICE(&s->gem);
    qdev_prop_set_uint32(DEVICE(sbd), "revision", RP1_GEM_REVISION);
    qdev_prop_set_bit(DEVICE(sbd), "tsu", true);
    qdev_prop_set_uint32(DEVICE(sbd), "tsu-hz", RP1_GEM_TSU_HZ);
    object_property_set_link(OBJECT(sbd), "dma", OBJECT(&s->dma),
                             &error_abort);
    if (!rp1_realize_child(s, sbd, errp)) {
        return false;
    }
    rp1_map(s, sbd, 0, RP1_ETH_BASE);
    sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(dev, RP1_INT_ETH));

    for (int i = 0; i < RP1_NUM_USB; i++) {
        DeviceState *xhci = DEVICE(&s->usb[i].sysbus_xhci);

        sbd = SYS_BUS_DEVICE(&s->usb[i]);
        qdev_prop_set_uint32(xhci, "intrs", RP1_USB_INTRS);
        qdev_prop_set_uint32(xhci, "slots", RP1_USB_SLOTS);
        qdev_prop_set_uint32(xhci, "p2", RP1_USB2_PORTS);
        qdev_prop_set_uint32(xhci, "p3", RP1_USB3_PORTS);
        object_property_set_link(OBJECT(xhci), "dma", OBJECT(&s->dma),
                                 &error_abort);
        if (!rp1_realize_child(s, sbd, errp)) {
            return false;
        }
        rp1_map(s, sbd, 0, RP1_USB_BASE(i));
        for (int v = 0; v < RP1_USB_INTRS; v++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(xhci), v, qdev_get_gpio_in(dev,
                (i ? RP1_INT_USBHOST1_0 : RP1_INT_USBHOST0_0) + v));
        }
    }

    sbd = SYS_BUS_DEVICE(&s->dmac);
    qdev_prop_set_uint32(DEVICE(sbd), "component-version", RP1_DMAC_VERSION);
    object_property_set_link(OBJECT(sbd), "dma", OBJECT(&s->dmac_bus),
                             &error_abort);
    if (!rp1_realize_child(s, sbd, errp)) {
        return false;
    }
    rp1_map(s, sbd, 0, RP1_DMA_BASE);
    sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(dev, RP1_INT_DMA));

    for (int i = 0; i < RP1_NUM_I2S; i++) {
        sbd = SYS_BUS_DEVICE(&s->i2s[i]);
        /* Datasheet, section 3.7: only the first makes the clocks */
        qdev_prop_set_bit(DEVICE(sbd), "producer", i == 0);
        qdev_prop_set_uint8(DEVICE(sbd), "channels", i == 2 ? 2 : 4);
        qdev_connect_clock_in(DEVICE(sbd), "i2sclk", s->clocks.clk_i2s);
        if (!rp1_realize_child(s, sbd, errp)) {
            return false;
        }
        rp1_map(s, sbd, 0, RP1_I2S_BASE(i));
        sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(dev, RP1_INT_I2S0 + i));
        rp1_connect_dma(s, DEVICE(sbd), RP1_DMA_I2S_RX(i));
    }
    return true;
}

static bool rp1_realize_unimp(RP1State *s, Error **errp)
{
    for (int i = 0; i < ARRAY_SIZE(rp1_unimp); i++) {
        DeviceState *dev = qdev_new(TYPE_UNIMPLEMENTED_DEVICE);

        qdev_prop_set_string(dev, "name", rp1_unimp[i].name);
        qdev_prop_set_uint64(dev, "size", rp1_unimp[i].size);
        if (!qdev_realize_and_unref(dev, &s->bus, errp)) {
            return false;
        }
        memory_region_add_subregion_overlap(&s->periph, rp1_unimp[i].base,
            sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 0),
            RP1_PLACEHOLDER_PRIORITY);
    }
    return true;
}

/* The capabilities of a C0 on a Raspberry Pi 5, by lspci */
static bool rp1_init_config(PCIDevice *pdev, Error **errp)
{
    uint8_t *conf = pdev->config;
    uint8_t *exp;

    pci_config_set_interrupt_pin(conf, 1);
    /* No subsystem IDs, where QEMU puts its own */
    pci_set_long(conf + PCI_SUBSYSTEM_VENDOR_ID, 0);

    if (pci_pm_init(pdev, RP1_CAP_PM, errp) < 0) {
        return false;
    }
    pci_set_word(conf + RP1_CAP_PM + PCI_PM_PMC,
                 3 | PCI_PM_CAP_AUX_POWER | PCI_PM_CAP_D1 | PCI_PM_CAP_PME_D0 |
                 PCI_PM_CAP_PME_D1 | PCI_PM_CAP_PME_D3hot |
                 PCI_PM_CAP_PME_D3cold);
    pci_set_word(conf + RP1_CAP_PM + PCI_PM_CTRL, PCI_PM_CTRL_NO_SOFT_RESET);
    pci_set_word(pdev->wmask + RP1_CAP_PM + PCI_PM_CTRL,
                 PCI_PM_CTRL_STATE_MASK | PCI_PM_CTRL_PME_ENABLE);
    pci_set_word(pdev->w1cmask + RP1_CAP_PM + PCI_PM_CTRL,
                 PCI_PM_CTRL_PME_STATUS);

    if (pcie_endpoint_cap_init(pdev, RP1_CAP_EXP) < 0) {
        error_setg(errp, "failed to add the PCI Express capability");
        return false;
    }
    exp = conf + RP1_CAP_EXP;
    pci_set_long(exp + PCI_EXP_DEVCAP,
                 1 /* 256-byte payloads */ | PCI_EXP_DEVCAP_L0S |
                 PCI_EXP_DEVCAP_L1 | PCI_EXP_DEVCAP_RBER);
    pcie_cap_fill_link_ep_usp(pdev, QEMU_PCI_EXP_LNK_X4,
                              QEMU_PCI_EXP_LNK_5GT, false);
    /* ASPM L0s and L1, up to 1us and 2us to exit them */
    pci_long_test_and_clear_mask(exp + PCI_EXP_LNKCAP,
                                 PCI_EXP_LNKCAP_ASPMS | PCI_EXP_LNKCAP_L0SEL |
                                 PCI_EXP_LNKCAP_L1EL | PCI_EXP_LNKCAP_DLLLARC);
    pci_long_test_and_set_mask(exp + PCI_EXP_LNKCAP,
                               PCI_EXP_LNKCAP_ASPM_L0S |
                               PCI_EXP_LNKCAP_ASPM_L1 |
                               4 << ctz32(PCI_EXP_LNKCAP_L0SEL) |
                               1 << ctz32(PCI_EXP_LNKCAP_L1EL) |
                               BIT(22) /* ASPM optionality compliance */);
    pci_set_long(exp + PCI_EXP_DEVCAP2, PCI_EXP_DEVCAP2_COMP_TMOUT_DIS);
    pcie_cap_deverr_init(pdev);

    return pcie_aer_init(pdev, 2, RP1_CAP_AER, PCI_ERR_SIZEOF, errp) >= 0;
}

static void rp1_realize(PCIDevice *pdev, Error **errp)
{
    RP1State *s = RP1(pdev);
    Object *obj = OBJECT(pdev);

    if (!rp1_init_config(pdev, errp)) {
        return;
    }

    memory_region_init(&s->msix_bar, obj, "rp1.msix", RP1_MSIX_SIZE);
    if (msix_init(pdev, RP1_NUM_IRQS, &s->msix_bar, RP1_BAR_MSIX, 0,
                  &s->msix_bar, RP1_BAR_MSIX, RP1_MSIX_PBA, RP1_CAP_MSIX,
                  errp) < 0) {
        goto err_aer;
    }
    for (int n = 0; n < RP1_NUM_IRQS; n++) {
        msix_vector_use(pdev, n);
    }
    if (!memory_region_init_ram(&s->sram, obj, "rp1.sram", RP1_SRAM_SIZE,
                                errp)) {
        goto err_msix;
    }

    /* PCI memory, which the function reaches while its Bus Master bit is 1 */
    memory_region_init(&s->dma, obj, "rp1.dma", RP1_BUS_SIZE);
    memory_region_init_alias(&s->dma_pcie, obj, "rp1.dma-pcie",
                             &pdev->bus_master_container_region, 0,
                             RP1_BUS_PCIE_SIZE);
    memory_region_add_subregion(&s->dma, 0, &s->dma_pcie);
    memory_region_init_alias(&s->dma_sram, obj, "rp1.dma-sram", &s->sram, 0,
                             RP1_SRAM_SIZE);
    memory_region_add_subregion(&s->dma, RP1_BUS_SRAM_BASE, &s->dma_sram);

    /* Of the masters, only the DMA controller has to do with peripherals */
    memory_region_init(&s->dmac_bus, obj, "rp1.dmac-bus", RP1_BUS_SIZE);
    memory_region_init_alias(&s->dmac_dma, obj, "rp1.dmac-dma", &s->dma, 0,
                             RP1_BUS_SIZE);
    memory_region_add_subregion_overlap(&s->dmac_bus, 0, &s->dmac_dma, 0);
    memory_region_init_alias(&s->dmac_periph, obj, "rp1.dmac-periph",
                             &s->periph, 0, RP1_PERIPH_SIZE);
    memory_region_add_subregion_overlap(&s->dmac_bus, RP1_BUS_PERIPH_BASE,
                                        &s->dmac_periph, 1);

    if (!rp1_realize_peripherals(s, errp) || !rp1_realize_unimp(s, errp)) {
        goto err_msix;
    }

    pci_register_bar(pdev, RP1_BAR_MSIX, PCI_BASE_ADDRESS_SPACE_MEMORY,
                     &s->msix_bar);
    pci_register_bar(pdev, RP1_BAR_PERIPH, PCI_BASE_ADDRESS_SPACE_MEMORY,
                     &s->periph);
    pci_register_bar(pdev, RP1_BAR_SRAM, PCI_BASE_ADDRESS_SPACE_MEMORY,
                     &s->sram);
    return;

err_msix:
    msix_uninit(pdev, &s->msix_bar, &s->msix_bar);
err_aer:
    pcie_aer_exit(pdev);
    pcie_cap_exit(pdev);
}

static void rp1_init(Object *obj)
{
    RP1State *s = RP1(obj);

    qbus_init(&s->bus, sizeof(s->bus), TYPE_SYSTEM_BUS, DEVICE(obj), "rp1");
    qdev_init_gpio_in(DEVICE(obj), rp1_set_irq, RP1_NUM_IRQS);
    qdev_init_gpio_in_named(DEVICE(obj), rp1_set_spi_cs, "spi-cs",
                            RP1_NUM_SPI * RP1_SPI_MAX_CS);

    memory_region_init(&s->periph, obj, "rp1.periph", RP1_PERIPH_SIZE);
    memory_region_init_io(&s->sysinfo, obj, &rp1_sysinfo_ops, s,
                          "rp1.sysinfo", RP1_BLOCK_SIZE);
    memory_region_add_subregion(&s->periph, RP1_SYSINFO_BASE, &s->sysinfo);
    memory_region_init_io(&s->pcie_cfg, obj, &rp1_pcie_cfg_ops, s,
                          "rp1.pcie-cfg", RP1_BLOCK_SIZE);
    memory_region_add_subregion(&s->periph, RP1_PCIE_CFG_BASE, &s->pcie_cfg);
    memory_region_init_io(&s->ticks_mr, obj, &rp1_ticks_ops, s,
                          "rp1.ticks", RP1_BLOCK_SIZE);
    memory_region_add_subregion(&s->periph, RP1_TICKS_BASE, &s->ticks_mr);
    memory_region_init_io(&s->dma_tick_mr, obj, &rp1_dma_tick_ops, s,
                          "rp1.dma-tick", RP1_BLOCK_SIZE);
    memory_region_add_subregion(&s->periph, RP1_DMA_TICK_BASE,
                                &s->dma_tick_mr);
    memory_region_init_io(&s->eth_cfg_mr, obj, &rp1_eth_cfg_ops, s,
                          "rp1.eth-cfg", RP1_BLOCK_SIZE);
    memory_region_add_subregion(&s->periph, RP1_ETH_CFG_BASE, &s->eth_cfg_mr);

    object_initialize_child(obj, "clocks", &s->clocks, TYPE_RP1_CLOCKS);
    object_initialize_child(obj, "gpio", &s->gpio, TYPE_RP1_GPIO);
    object_initialize_child(obj, "pio", &s->pio, TYPE_RP1_PIO);
    object_initialize_child(obj, "firmware", &s->firmware, TYPE_RP1_FIRMWARE);
    for (int i = 0; i < RP1_NUM_UARTS; i++) {
        object_initialize_child(obj, "uart[*]", &s->uart[i], TYPE_PL011);
    }
    for (int i = 0; i < RP1_NUM_I2C; i++) {
        object_initialize_child(obj, "i2c[*]", &s->i2c[i],
                                TYPE_DESIGNWARE_I2C);
    }
    for (int i = 0; i < RP1_NUM_SPI; i++) {
        if (rp1_spi_info[i].num_cs) {
            g_autofree char *name = g_strdup_printf("spi%d", i);

            object_initialize_child(obj, name, &s->spi[i], TYPE_DW_APB_SSI);
        }
    }
    object_initialize_child(obj, "adc", &s->adc, TYPE_RP1_ADC);
    for (int i = 0; i < RP1_NUM_PWM; i++) {
        object_initialize_child(obj, "pwm[*]", &s->pwm[i], TYPE_RP1_PWM);
    }
    for (int i = 0; i < RP1_NUM_SDIO; i++) {
        object_initialize_child(obj, "sdio[*]", &s->sdio[i], TYPE_RP1_SDIO);
    }
    /* A board with another PHY changes these */
    object_initialize_child(obj, "gem", &s->gem, TYPE_CADENCE_GEM);
    qdev_prop_set_uint8(DEVICE(&s->gem), "phy-addr", RP1_GEM_PHY_ADDR);
    qdev_prop_set_uint32(DEVICE(&s->gem), "phy-id", RP1_GEM_PHY_ID);
    for (int i = 0; i < RP1_NUM_USB; i++) {
        object_initialize_child(obj, "usb[*]", &s->usb[i], TYPE_USB_DWC3);
    }
    object_initialize_child(obj, "dmac", &s->dmac, TYPE_DW_AXI_DMAC);
    for (int i = 0; i < RP1_NUM_I2S; i++) {
        object_initialize_child(obj, "i2s[*]", &s->i2s[i], TYPE_DESIGNWARE_I2S);
    }
}

/* The peripherals drive their lines again in their own hold phases */
static void rp1_reset_enter(Object *obj, ResetType type)
{
    RP1State *s = RP1(obj);

    s->control = R_PCIE_CONTROL_APP_LTSSM_ENABLE_MASK;
    memset(s->msix_cfg, 0, sizeof(s->msix_cfg));
    s->lines = 0;
    s->masked = 0;
    s->asserted = 0;
    rp1_regfile_reset(rp1_ticks_regs, RP1_NUM_TICKS_REGS, s->ticks);
    rp1_regfile_reset(rp1_dma_tick_regs, RP1_NUM_DMA_TICK_REGS, s->dma_tick);
    rp1_regfile_reset(rp1_eth_cfg_regs, RP1_NUM_ETH_CFG_REGS, s->eth_cfg);
    rp1_regfile_reset(rp1_pcie_ext_regs, RP1_NUM_PCIE_EXT_REGS, s->pcie_ext);
}

/*
 * The SPI devices do not know the level of their chip selects until these
 * change, and start as if they were low: tell them.
 */
static void rp1_reset_exit(Object *obj, ResetType type)
{
    RP1State *s = RP1(obj);

    for (int i = 0; i < RP1_NUM_SPI; i++) {
        for (int cs = 0; cs < rp1_spi_info[i].num_cs; cs++) {
            bool level = !rp1_spi_on_header(i) ||
                         extract64(s->gpio.level, rp1_spi_cs[i][cs].pin, 1);

            rp1_set_spi_cs(s, i * RP1_SPI_MAX_CS + cs, level);
        }
    }
}

static const VMStateDescription vmstate_rp1 = {
    .name = TYPE_RP1,
    /* Before the USB controllers on it, which read the memory through it */
    .priority = MIG_PRI_IOMMU,
    .version_id = 2,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, RP1State),
        VMSTATE_STRUCT(parent_obj.exp.aer_log, RP1State, 0,
                       vmstate_pcie_aer_log, PCIEAERLog),
        VMSTATE_MSIX(parent_obj, RP1State),
        VMSTATE_UINT32(control, RP1State),
        VMSTATE_UINT32_ARRAY(msix_cfg, RP1State, RP1_NUM_MSIX_CFG),
        VMSTATE_UINT64(lines, RP1State),
        VMSTATE_UINT64(masked, RP1State),
        VMSTATE_UINT64(asserted, RP1State),
        VMSTATE_UINT32_ARRAY(ticks, RP1State, RP1_NUM_TICKS_REGS),
        VMSTATE_UINT32_ARRAY(dma_tick, RP1State, RP1_NUM_DMA_TICK_REGS),
        VMSTATE_UINT32_ARRAY(eth_cfg, RP1State, RP1_NUM_ETH_CFG_REGS),
        VMSTATE_UINT32_ARRAY(pcie_ext, RP1State, RP1_NUM_PCIE_EXT_REGS),
        VMSTATE_END_OF_LIST()
    }
};

static void rp1_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    k->realize = rp1_realize;
    k->vendor_id = RP1_PCI_VENDOR_ID;
    k->device_id = RP1_PCI_DEVICE_ID;
    k->revision = RP1_PCI_REVISION;
    k->class_id = PCI_CLASS_NETWORK_ETHERNET;
    rc->phases.enter = rp1_reset_enter;
    rc->phases.exit = rp1_reset_exit;
    dc->vmsd = &vmstate_rp1;
    dc->desc = "Raspberry Pi RP1 peripheral controller";
    /* Soldered to its board, which wires it up */
    dc->user_creatable = false;
    dc->hotpluggable = false;
}

static const TypeInfo rp1_types[] = {
    {
        .name           = TYPE_RP1,
        .parent         = TYPE_PCI_DEVICE,
        .instance_size  = sizeof(RP1State),
        .instance_init  = rp1_init,
        .class_init     = rp1_class_init,
        .interfaces     = (const InterfaceInfo[]) {
            { INTERFACE_PCIE_DEVICE },
            { },
        },
    },
};

DEFINE_TYPES(rp1_types)
