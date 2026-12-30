/*
 * Raspberry Pi RP1 in a device tree
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The modelled peripherals that Linux has bindings for, laid out as Linux's
 * own trees have them (arch/arm64/boot/dts/broadcom/rp1-common.dtsi and
 * bcm2712-rpi-5-b.dts, v7.4): the RP1's PCI function, under its root port,
 * with a bus onto BAR1. The nodes have the RP1's own addresses. The UARTs,
 * which are not in those trees, are as in the Raspberry Pi firmware's.
 *
 * The DMA controller and the I2S controllers it feeds are left out: mainline's
 * driver gives it the peripherals' addresses as the CPU has them, where it
 * needs those of the RP1's bus.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/misc/rp1_map.h"
#include "hw/misc/rp1_fdt.h"
#include "system/device_tree.h"

#define RP1_FDT_PORT    "pci@0,0"
#define RP1_FDT_DEV     RP1_FDT_PORT "/dev@0,0"
#define RP1_FDT_BUS     RP1_FDT_DEV "/pci-ep-bus@1"

/*
 * The register sizes the device tree gives the nodes, as Linux's trees
 * have them (the model's own sizes can differ: rp1_clocks.h, rp1_pwm.h)
 */
#define RP1_FDT_BLOCK_SIZE      0x1000
#define RP1_FDT_ETH_SIZE        0x4000
#define RP1_FDT_GPIO_SIZE       0xc000
#define RP1_FDT_PWM_SIZE        0x100
#define RP1_FDT_SPI_SIZE        0x130
#define RP1_FDT_CLOCKS_SIZE     0x10038
#define RP1_FDT_USB_SIZE        0x100000

/* The peripherals' addresses on the RP1's bus */
#define RP1_FDT_BASE    0x40000000

/* include/dt-bindings/interrupt-controller/irq.h */
#define IRQ_TYPE_EDGE_RISING    1
#define IRQ_TYPE_LEVEL_HIGH     4

char *rp1_fdt_node_path(const char *pcie, const char *name)
{
    return g_strdup_printf("%s/" RP1_FDT_BUS "/%s", pcie, name);
}

char *rp1_fdt_peripheral_path(const char *pcie, const char *type,
                              uint32_t offset)
{
    g_autofree char *name = g_strdup_printf("%s@%x", type,
                                            RP1_FDT_BASE + offset);
    return rp1_fdt_node_path(pcie, name);
}

/* Add the node of the peripheral at @offset in BAR1; its path, to be freed */
static char *rp1_fdt_node(void *fdt, const char *pcie, const char *type,
                          const char *compatible, uint32_t offset,
                          uint32_t size)
{
    char *path = rp1_fdt_peripheral_path(pcie, type, offset);

    qemu_fdt_add_subnode(fdt, path);
    qemu_fdt_setprop_string(fdt, path, "compatible", compatible);
    qemu_fdt_setprop_cells(fdt, path, "reg", 0, RP1_FDT_BASE + offset,
                           0, size);
    return path;
}

static void rp1_fdt_usb(void *fdt, const char *pcie, uint32_t offset, int irq)
{
    static const uint8_t max_burst = 8, thr_num_pkt = 2;
    g_autofree char *path = rp1_fdt_node(fdt, pcie, "usb", "snps,dwc3",
                                         offset, RP1_FDT_USB_SIZE);

    qemu_fdt_setprop_cells(fdt, path, "interrupts", irq, IRQ_TYPE_EDGE_RISING);
    qemu_fdt_setprop_string(fdt, path, "dr_mode", "host");
    qemu_fdt_setprop(fdt, path, "usb3-lpm-capable", NULL, 0);
    qemu_fdt_setprop(fdt, path, "snps,dis_rxdet_inp3_quirk", NULL, 0);
    qemu_fdt_setprop(fdt, path, "snps,parkmode-disable-hs-quirk", NULL, 0);
    qemu_fdt_setprop(fdt, path, "snps,parkmode-disable-ss-quirk", NULL, 0);
    qemu_fdt_setprop(fdt, path, "snps,tx-max-burst", &max_burst, 1);
    qemu_fdt_setprop(fdt, path, "snps,tx-thr-num-pkt", &thr_num_pkt, 1);
    qemu_fdt_setprop_string(fdt, path, "status", "disabled");
}

static void rp1_fdt_ethernet(void *fdt, const char *pcie, uint32_t clocks)
{
    static const char clock_names[] = "pclk\0hclk\0tx_clk\0tsu_clk";
    static const uint8_t mac[6];
    g_autofree char *path = rp1_fdt_node(fdt, pcie, "ethernet",
                                         "raspberrypi,rp1-gem",
                                         RP1_ETH_BASE,
                                         RP1_FDT_ETH_SIZE);

    qemu_fdt_setprop_cells(fdt, path, "interrupts", RP1_INT_ETH,
                           IRQ_TYPE_LEVEL_HIGH);
    qemu_fdt_setprop_cells(fdt, path, "clocks", clocks, RP1_CLK_SYS,
                           clocks, RP1_CLK_SYS, clocks, RP1_CLK_ETH,
                           clocks, RP1_CLK_ETH_TSU);
    qemu_fdt_setprop(fdt, path, "clock-names", clock_names,
                     sizeof(clock_names));
    qemu_fdt_setprop_cells(fdt, path, "assigned-clocks",
                           clocks, RP1_CLK_ETH_TSU, clocks, RP1_CLK_ETH);
    qemu_fdt_setprop_cells(fdt, path, "assigned-clock-rates",
                           RP1_GEM_TSU_HZ, 125000000);
    qemu_fdt_setprop(fdt, path, "local-mac-address", mac, sizeof(mac));
    qemu_fdt_setprop_cell(fdt, path, "#address-cells", 1);
    qemu_fdt_setprop_cell(fdt, path, "#size-cells", 0);
    qemu_fdt_setprop_string(fdt, path, "status", "disabled");
}

static void rp1_fdt_gpio(void *fdt, const char *pcie)
{
    g_autofree char *path = rp1_fdt_node(fdt, pcie, "pinctrl",
                                         "raspberrypi,rp1-gpio",
                                         RP1_IO_BANK_BASE,
                                         RP1_FDT_GPIO_SIZE);

    qemu_fdt_setprop_cells(fdt, path, "reg",
                           0, RP1_FDT_BASE + RP1_IO_BANK_BASE,
                           0, RP1_FDT_GPIO_SIZE,
                           0, RP1_FDT_BASE + RP1_SYS_RIO_BASE,
                           0, RP1_FDT_GPIO_SIZE,
                           0, RP1_FDT_BASE + RP1_PADS_BASE,
                           0, RP1_FDT_GPIO_SIZE);
    qemu_fdt_setprop(fdt, path, "gpio-controller", NULL, 0);
    qemu_fdt_setprop_cell(fdt, path, "#gpio-cells", 2);
    qemu_fdt_setprop(fdt, path, "interrupt-controller", NULL, 0);
    qemu_fdt_setprop_cell(fdt, path, "#interrupt-cells", 2);
    qemu_fdt_setprop_cells(fdt, path, "interrupts",
                           RP1_INT_IO_BANK0, IRQ_TYPE_LEVEL_HIGH,
                           RP1_INT_IO_BANK0 + 1, IRQ_TYPE_LEVEL_HIGH,
                           RP1_INT_IO_BANK0 + 2, IRQ_TYPE_LEVEL_HIGH);
    qemu_fdt_setprop_cell(fdt, path, "phandle", qemu_fdt_alloc_phandle(fdt));
}

static void rp1_fdt_pwm(void *fdt, const char *pcie, uint32_t clocks,
                        uint32_t offset, int clock)
{
    g_autofree char *path = rp1_fdt_node(fdt, pcie, "pwm",
                                         "raspberrypi,rp1-pwm", offset,
                                         RP1_FDT_PWM_SIZE);

    qemu_fdt_setprop_cells(fdt, path, "clocks", clocks, clock);
    qemu_fdt_setprop_cells(fdt, path, "assigned-clocks", clocks, clock);
    qemu_fdt_setprop_cell(fdt, path, "assigned-clock-rates", 50000000);
    qemu_fdt_setprop_cell(fdt, path, "#pwm-cells", 3);
    qemu_fdt_setprop_string(fdt, path, "status", "disabled");
}

static void rp1_fdt_i2c(void *fdt, const char *pcie, uint32_t clocks, int n)
{
    g_autofree char *path = rp1_fdt_node(fdt, pcie, "i2c",
                                         "snps,designware-i2c",
                                         RP1_I2C_BASE(n), RP1_FDT_BLOCK_SIZE);

    qemu_fdt_setprop_cells(fdt, path, "interrupts", RP1_INT_I2C0 + n,
                           IRQ_TYPE_LEVEL_HIGH);
    qemu_fdt_setprop_cells(fdt, path, "clocks", clocks, RP1_CLK_SYS);
    qemu_fdt_setprop_cell(fdt, path, "i2c-scl-rising-time-ns", 65);
    qemu_fdt_setprop_cell(fdt, path, "i2c-scl-falling-time-ns", 100);
    qemu_fdt_setprop_cell(fdt, path, "#address-cells", 1);
    qemu_fdt_setprop_cell(fdt, path, "#size-cells", 0);
    qemu_fdt_setprop_string(fdt, path, "status", "disabled");
}

static void rp1_fdt_spi(void *fdt, const char *pcie, uint32_t clocks,
                        uint32_t offset, int irq, int num_cs)
{
    g_autofree char *path = rp1_fdt_node(fdt, pcie, "spi", "snps,dw-apb-ssi",
                                         offset, RP1_FDT_SPI_SIZE);

    qemu_fdt_setprop_cells(fdt, path, "interrupts", irq, IRQ_TYPE_LEVEL_HIGH);
    qemu_fdt_setprop_cells(fdt, path, "clocks", clocks, RP1_CLK_SYS);
    qemu_fdt_setprop_string(fdt, path, "clock-names", "ssi_clk");
    qemu_fdt_setprop_cell(fdt, path, "#address-cells", 1);
    qemu_fdt_setprop_cell(fdt, path, "#size-cells", 0);
    qemu_fdt_setprop_cell(fdt, path, "num-cs", num_cs);
    qemu_fdt_setprop_string(fdt, path, "status", "disabled");
}

static void rp1_fdt_uart(void *fdt, const char *pcie, uint32_t clocks, int n)
{
    static const char compatible[] = "arm,pl011\0arm,primecell";
    static const char clock_names[] = "uartclk\0apb_pclk";
    g_autofree char *path = rp1_fdt_node(fdt, pcie, "serial", "arm,pl011",
                                         RP1_UART_BASE(n), RP1_FDT_BLOCK_SIZE);

    qemu_fdt_setprop(fdt, path, "compatible", compatible, sizeof(compatible));
    qemu_fdt_setprop_cells(fdt, path, "interrupts", RP1_INT_UART(n),
                           IRQ_TYPE_LEVEL_HIGH);
    qemu_fdt_setprop_cells(fdt, path, "clocks", clocks, RP1_CLK_UART,
                           clocks, RP1_CLK_SYS);
    qemu_fdt_setprop(fdt, path, "clock-names", clock_names,
                     sizeof(clock_names));
    qemu_fdt_setprop_string(fdt, path, "status", "disabled");
}

static void rp1_fdt_clocks(void *fdt, const char *pcie, uint32_t phandle,
                           uint32_t xosc)
{
    g_autofree char *path = rp1_fdt_node(fdt, pcie, "clocks",
                                         "raspberrypi,rp1-clocks",
                                         RP1_CLOCKS_BASE,
                                         RP1_FDT_CLOCKS_SIZE);

    qemu_fdt_setprop_cell(fdt, path, "#clock-cells", 1);
    qemu_fdt_setprop_cell(fdt, path, "clocks", xosc);
    qemu_fdt_setprop_cells(fdt, path, "assigned-clocks",
                           phandle, RP1_PLL_SYS_CORE, phandle, RP1_PLL_SYS,
                           phandle, RP1_PLL_SYS_SEC, phandle, RP1_CLK_SYS);
    qemu_fdt_setprop_cells(fdt, path, "assigned-clock-rates",
                           1000000000, 200000000, 125000000, 200000000);
    qemu_fdt_setprop_cell(fdt, path, "phandle", phandle);
}

/* The root port, the PCI function and the bus behind its BAR1 */
static void rp1_fdt_bridges(void *fdt, const char *pcie)
{
    g_autofree char *port = g_strdup_printf("%s/" RP1_FDT_PORT, pcie);
    g_autofree char *dev = g_strdup_printf("%s/" RP1_FDT_DEV, pcie);
    g_autofree char *bus = g_strdup_printf("%s/" RP1_FDT_BUS, pcie);

    qemu_fdt_add_subnode(fdt, port);
    qemu_fdt_setprop_cells(fdt, port, "reg", 0, 0, 0, 0, 0);
    qemu_fdt_setprop(fdt, port, "ranges", NULL, 0);
    qemu_fdt_setprop_cells(fdt, port, "bus-range", 0, 1);
    qemu_fdt_setprop_string(fdt, port, "device_type", "pci");
    qemu_fdt_setprop_cell(fdt, port, "#address-cells", 3);
    qemu_fdt_setprop_cell(fdt, port, "#size-cells", 2);

    qemu_fdt_add_subnode(fdt, dev);
    qemu_fdt_setprop_string(fdt, dev, "compatible", "pci1de4,1");
    /* Device 0 of bus 1; its BAR 1 is what the bus below calls 1 */
    qemu_fdt_setprop_cells(fdt, dev, "reg", 0x10000, 0, 0, 0, 0);
    qemu_fdt_setprop_cells(fdt, dev, "ranges", RP1_BAR_PERIPH, 0, 0,
                           0x82010000, 0, 0, 0, RP1_PERIPH_SIZE);
    qemu_fdt_setprop(fdt, dev, "interrupt-controller", NULL, 0);
    qemu_fdt_setprop_cell(fdt, dev, "#interrupt-cells", 2);
    qemu_fdt_setprop_cell(fdt, dev, "#address-cells", 3);
    qemu_fdt_setprop_cell(fdt, dev, "#size-cells", 2);

    qemu_fdt_add_subnode(fdt, bus);
    qemu_fdt_setprop_string(fdt, bus, "compatible", "simple-bus");
    qemu_fdt_setprop_cells(fdt, bus, "ranges", 0, RP1_FDT_BASE,
                           RP1_BAR_PERIPH, 0, 0, 0, RP1_PERIPH_SIZE);
    /* 64 GiB of RAM at the PCI address the root complex gives it */
    qemu_fdt_setprop_cells(fdt, bus, "dma-ranges", 0x10, 0,
                           0x43000000, 0x10, 0, 0x10, 0);
    qemu_fdt_setprop_cell(fdt, bus, "#address-cells", 2);
    qemu_fdt_setprop_cell(fdt, bus, "#size-cells", 2);
}

void rp1_fdt_populate(void *fdt, const char *pcie)
{
    /* In the order of their addresses; SPI4 and SPI7 have no model */
    static const uint8_t spi[] = { 8, 0, 1, 2, 3, 5, 6 };
    const char *xosc_path = "/clock-50000000";
    uint32_t xosc = qemu_fdt_alloc_phandle(fdt);
    uint32_t clocks = qemu_fdt_alloc_phandle(fdt);
    unsigned modelled = 0;

    for (int i = 0; i < RP1_NUM_SPI; i++) {
        modelled += rp1_spi_info[i].num_cs > 0;
    }
    assert(modelled == ARRAY_SIZE(spi));

    qemu_fdt_add_subnode(fdt, xosc_path);
    qemu_fdt_setprop_string(fdt, xosc_path, "compatible", "fixed-clock");
    qemu_fdt_setprop_cell(fdt, xosc_path, "#clock-cells", 0);
    qemu_fdt_setprop_string(fdt, xosc_path, "clock-output-names", "rp1-xosc");
    qemu_fdt_setprop_cell(fdt, xosc_path, "clock-frequency", 50000000);
    qemu_fdt_setprop_cell(fdt, xosc_path, "phandle", xosc);

    /* In reverse, since libfdt adds each subnode first */
    rp1_fdt_bridges(fdt, pcie);
    rp1_fdt_usb(fdt, pcie, RP1_USB_BASE(1), RP1_INT_USBHOST1_0);
    rp1_fdt_usb(fdt, pcie, RP1_USB_BASE(0), RP1_INT_USBHOST0_0);
    rp1_fdt_ethernet(fdt, pcie, clocks);
    rp1_fdt_gpio(fdt, pcie);
    rp1_fdt_pwm(fdt, pcie, clocks, RP1_PWM_BASE(1), RP1_CLK_PWM1);
    rp1_fdt_pwm(fdt, pcie, clocks, RP1_PWM_BASE(0), RP1_CLK_PWM0);
    for (int i = RP1_NUM_I2C - 1; i >= 0; i--) {
        rp1_fdt_i2c(fdt, pcie, clocks, i);
    }
    for (int i = ARRAY_SIZE(spi) - 1; i >= 0; i--) {
        const RP1SPIInfo *info = &rp1_spi_info[spi[i]];

        assert(info->num_cs);
        rp1_fdt_spi(fdt, pcie, clocks, info->base, info->irq, info->num_cs);
    }
    for (int i = RP1_NUM_UARTS - 1; i >= 0; i--) {
        rp1_fdt_uart(fdt, pcie, clocks, i);
    }
    rp1_fdt_clocks(fdt, pcie, clocks, xosc);
}
