/*
 * Raspberry Pi 5 Model B: its device tree
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The built-in tree, given without -dtb, and what the firmware changes in
 * any tree before it starts the OS
 */

#include "qemu/osdep.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/guest-random.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/core/loader.h"
#include "hw/misc/rp1_fdt.h"
#include "standard-headers/linux/input.h"
#include "system/device_tree.h"
#include <libfdt.h>
#include "raspi5b_internal.h"

/* include/dt-bindings/gpio/gpio.h */
#define RASPI5B_FDT_GPIO_ACTIVE_HIGH    0
#define RASPI5B_FDT_GPIO_ACTIVE_LOW     1
/* include/dt-bindings/interrupt-controller/irq.h */
#define RASPI5B_FDT_IRQ_LEVEL_LOW       8

/* The SD card's supply and the signalling voltages, in microvolts */
#define RASPI5B_FDT_SD_3V3              3300000
#define RASPI5B_FDT_SD_1V8              1800000

/*
 * The memory the firmware's device tree reserves for BL31 (atf@0), which
 * the built-in tree extends to cover a larger armstub, in steps of 64 KiB,
 * the largest page size of arm64 Linux
 */
#define RASPI5B_ARMSTUB_RESERVED        0x80000
#define RASPI5B_ARMSTUB_RESERVED_ALIGN  (64 * KiB)

/*
 * The bootloader configuration the firmware copies into its own memory
 * for the OS, which finds it through /reserved-memory/nvram@0 (alias
 * blconfig): a Pi 5's default, rated for the bench supply the machine
 * reports in /chosen/power, which the firmware takes from
 * PSU_MAX_CURRENT (in mA) without USB-PD negotiation.
 */
#define RASPI5B_PSU_MAX_CURRENT         5000
static const char raspi5b_blconfig[] =
    "[all]\n"
    "BOOT_UART=1\n"
    "POWER_OFF_ON_HALT=0\n"
    "BOOT_ORDER=0xf461\n"
    "PSU_MAX_CURRENT=" stringify(RASPI5B_PSU_MAX_CURRENT) "\n";

/* Where the copy goes: VideoCore memory the model leaves unused */
#define RASPI5B_BLCONFIG_ADDR           (BCM2712_VC_RAM_BASE + 512 * KiB)

/*
 * /chosen/bootloader/boot-mode, as BOOT_ORDER numbers them: RPIBOOT, in
 * which the host supplies the boot files, as QEMU's -kernel, -dtb and
 * -initrd do
 */
#define RASPI5B_BOOT_MODE_RPIBOOT       3

/* Size of the rng-seed the machine gives, as QEMU's virt machine does */
#define RASPI5B_RNG_SEED_SIZE           32

/*
 * Device tree nodes for hardware that is not modelled yet. They are marked
 * disabled rather than deleted so that phandle references stay valid. The
 * list shrinks as models land; a device behind a newly modelled one, such
 * as the Bluetooth radio on UARTA, joins it while it stays unmodelled, as
 * does a device whose driver needs one that is not. See docs/PLAN.md.
 */
static const char *const raspi5b_unmodelled_compatibles[] = {
    "brcm,2712-v3d",
    "brcm,bcm2712-vc6",
    "brcm,bcm2712-hvs",
    "brcm,bcm2712-hdmi0",
    "brcm,bcm2712-hdmi1",
    "brcm,bcm2712-pixelvalve0",
    "brcm,bcm2712-pixelvalve1",
    "brcm,bcm2712-mop",
    "brcm,bcm2712-moplet",
    "brcm,bcm2712-pispbe",
    /* Nodes only present in the Raspberry Pi downstream device tree */
    "brcm,bcm2712-iommu",
    "brcm,bcm2712-iommuc",
    "brcm,bcm2712-dma",
    "brcm,bcm2712-hevc-dec",
    "raspberrypi,pispbe",
    "brcm,syscon-piarbctl",
    "brcm,brcm2711-dvp",
    "brcm,bcm2835-spi",
    /* A client of the VideoCore firmware (mailbox) */
    "raspberrypi,rpi-otp",
    /*
     * The firmware's framebuffer, whose Linux driver (bcm2708_fb) takes a
     * channel of the DMA controller above
     */
    "brcm,bcm2708-fb",
    /* The RP1's peripherals */
    "raspberrypi,rp1-audio-out",
    /*
     * Behind modelled devices: the Bluetooth radio on UARTA, the Wi-Fi
     * radio on SDIO2
     */
    "brcm,bcm43438-bt",
    "brcm,bcm4329-fmac",
};

/*
 * With -smp below 4, mark the CPU nodes of absent cores "fail": unlike
 * "disabled", which means "can be brought online", Linux skips failed CPU
 * nodes entirely instead of trying to start them with PSCI CPU_ON.
 */
static void raspi5b_fdt_fail_absent_cpus(void *fdt, unsigned int num_cpus)
{
    g_autoptr(GPtrArray) absent = g_ptr_array_new_with_free_func(g_free);
    int cpus = fdt_path_offset(fdt, "/cpus");
    int node;

    if (cpus < 0) {
        return;
    }
    /* Collect paths first: setting a property moves node offsets */
    fdt_for_each_subnode(node, fdt, cpus) {
        const char *type = fdt_getprop(fdt, node, "device_type", NULL);
        int len;
        const fdt32_t *reg = fdt_getprop(fdt, node, "reg", &len);
        char path[128];

        /* The low cell holds Aff0..Aff2 whatever /cpus #address-cells is */
        if (!type || strcmp(type, "cpu") || !reg || len < sizeof(*reg) ||
            ((fdt32_to_cpu(reg[len / sizeof(*reg) - 1]) >> ARM_AFF1_SHIFT)
             & 0xff) < num_cpus ||
            fdt_get_path(fdt, node, path, sizeof(path))) {
            continue;
        }
        g_ptr_array_add(absent, g_strdup(path));
    }
    for (unsigned int i = 0; i < absent->len; i++) {
        qemu_fdt_setprop_string(fdt, g_ptr_array_index(absent, i),
                                "status", "fail");
    }
}

/*
 * Like the firmware, leave the VideoCore's memory at the top of the first
 * GiB out of the memory node that arm_load_dtb() wrote: it replaces every
 * /memory node of the tree with one "/memory@0", which libfdt also finds
 * by the unit-address-less "/memory".
 */
static void raspi5b_fdt_memory(void *fdt, uint64_t ram_size)
{
    uint32_t acells = qemu_fdt_getprop_cell(fdt, "/", "#address-cells",
                                            NULL, &error_fatal);
    uint32_t scells = qemu_fdt_getprop_cell(fdt, "/", "#size-cells",
                                            NULL, &error_fatal);
    int rc;

    if (ram_size > BCM2712_VC_RAM_WINDOW) {
        rc = qemu_fdt_setprop_sized_cells(fdt, "/memory", "reg",
                acells, BCM2712_RAM_BASE, scells, BCM2712_VC_RAM_BASE,
                acells, BCM2712_RAM_BASE + BCM2712_VC_RAM_WINDOW,
                scells, ram_size - BCM2712_VC_RAM_WINDOW);
    } else {
        rc = qemu_fdt_setprop_sized_cells(fdt, "/memory", "reg",
                acells, BCM2712_RAM_BASE, scells, BCM2712_VC_RAM_BASE);
    }
    if (rc < 0) {
        error_report("raspi5b: cannot set the device tree memory node");
        exit(EXIT_FAILURE);
    }
}

/* The GPIO lines' names on the board, as the firmware's tree has them */
static const char raspi5b_gio_line_names[] =
    "-\0" "2712_BOOT_CS_N\0" "2712_BOOT_MISO\0" "2712_BOOT_MOSI\0"
    "2712_BOOT_SCLK\0" "-\0" "-\0" "-\0" "-\0" "-\0" "-\0" "-\0" "-\0" "-\0"
    "PCIE_SDA\0" "PCIE_SCL\0" "-\0" "-\0" "-\0" "-\0" "PWR_GPIO\0"
    "2712_G21_FS\0" "-\0" "-\0" "BT_RTS\0" "BT_CTS\0" "BT_TXD\0" "BT_RXD\0"
    "WL_ON\0" "BT_ON\0" "WIFI_SDIO_CLK\0" "WIFI_SDIO_CMD\0" "WIFI_SDIO_D0\0"
    "WIFI_SDIO_D1\0" "WIFI_SDIO_D2\0" "WIFI_SDIO_D3";

/* The D0 stepping has GPIO 1-4, 10-15 and 18-35 */
static const char raspi5b_gio_line_names_d0[] =
    "\0" "2712_BOOT_CS_N\0" "2712_BOOT_MISO\0" "2712_BOOT_MOSI\0"
    "2712_BOOT_SCLK\0" "\0" "\0" "\0" "\0" "\0" "-\0" "-\0" "-\0" "-\0"
    "PCIE_SDA\0" "PCIE_SCL\0" "\0" "\0" "-\0" "-\0" "PWR_GPIO\0"
    "2712_G21_FS\0" "-\0" "-\0" "BT_RTS\0" "BT_CTS\0" "BT_TXD\0" "BT_RXD\0"
    "WL_ON\0" "BT_ON\0" "WIFI_SDIO_CLK\0" "WIFI_SDIO_CMD\0" "WIFI_SDIO_D0\0"
    "WIFI_SDIO_D1\0" "WIFI_SDIO_D2\0" "WIFI_SDIO_D3";

static const char raspi5b_gio_aon_line_names[] =
    "RP1_SDA\0" "RP1_SCL\0" "RP1_RUN\0" "SD_IOVDD_SEL\0" "SD_PWR_ON\0"
    "SD_CDET_N\0" "SD_FLG_N\0" "-\0" "2712_WAKE\0" "2712_STAT_LED\0" "-\0"
    "-\0" "PMIC_INT\0" "UART_TX_FS\0" "UART_RX_FS\0" "-\0" "-\0" "\0" "\0"
    "\0" "\0" "\0" "\0" "\0" "\0" "\0" "\0" "\0" "\0" "\0" "\0" "\0"
    "HDMI0_SCL\0" "HDMI0_SDA\0" "HDMI1_SCL\0" "HDMI1_SDA\0" "PMIC_SCL\0"
    "PMIC_SDA";

/* The D0 stepping has no always-on GPIO 7, 10, 11, 15 and 16 */
static const char raspi5b_gio_aon_line_names_d0[] =
    "RP1_SDA\0" "RP1_SCL\0" "RP1_RUN\0" "SD_IOVDD_SEL\0" "SD_PWR_ON\0"
    "SD_CDET_N\0" "SD_FLG_N\0" "\0" "2712_WAKE\0" "2712_STAT_LED\0" "\0"
    "\0" "PMIC_INT\0" "UART_TX_FS\0" "UART_RX_FS\0" "\0" "\0" "\0" "\0"
    "\0" "\0" "\0" "\0" "\0" "\0" "\0" "\0" "\0" "\0" "\0" "\0" "\0"
    "HDMI0_SCL\0" "HDMI0_SDA\0" "HDMI1_SCL\0" "HDMI1_SDA\0" "PMIC_SCL\0"
    "PMIC_SDA";

/*
 * The board's GPIO lines: the second bank of GIO has only the 4 lines the
 * board uses, and the lines have the names the firmware's tree gives them.
 * The power button, with the state of its pin, and the activity LED, as
 * the firmware's tree has them but under node names their bindings
 * accept. The power LED hangs off RP1: it is left out, because Linux's LED
 * driver would then keep the activity LED waiting for RP1's too.
 */
static void raspi5b_fdt_gpio_users(void *fdt, BCM2712Stepping stepping)
{
    g_autofree char *gio = bcm2712_fdt_node_path(fdt, BCM2712_GIO);
    g_autofree char *gio_aon = bcm2712_fdt_node_path(fdt, BCM2712_GIO_AON);
    g_autofree char *pinctrl = bcm2712_fdt_node_path(fdt, BCM2712_PINCTRL);
    g_autofree char *button_pin = g_strdup_printf(
        "%s/pwr-button-default-state", pinctrl);
    g_autofree char *button_gpio = g_strdup_printf(
        "gpio%d", RASPI5B_GIO_PWR_BUTTON);
    uint32_t button_pin_phandle = qemu_fdt_alloc_phandle(fdt);
    uint32_t gio_widths[] = { cpu_to_be32(32), cpu_to_be32(4) };
    const char *button = "/gpio-keys/power-button";
    const char *led = "/leds/led-act";

    qemu_fdt_setprop(fdt, gio, "brcm,gpio-bank-widths", gio_widths,
                     sizeof(gio_widths));
    if (stepping == BCM2712_D0) {
        qemu_fdt_setprop(fdt, gio, "gpio-line-names",
                         raspi5b_gio_line_names_d0,
                         sizeof(raspi5b_gio_line_names_d0));
        qemu_fdt_setprop(fdt, gio_aon, "gpio-line-names",
                         raspi5b_gio_aon_line_names_d0,
                         sizeof(raspi5b_gio_aon_line_names_d0));
    } else {
        qemu_fdt_setprop(fdt, gio, "gpio-line-names", raspi5b_gio_line_names,
                         sizeof(raspi5b_gio_line_names));
        qemu_fdt_setprop(fdt, gio_aon, "gpio-line-names",
                         raspi5b_gio_aon_line_names,
                         sizeof(raspi5b_gio_aon_line_names));
    }

    qemu_fdt_add_subnode(fdt, button_pin);
    qemu_fdt_setprop_string(fdt, button_pin, "function", "gpio");
    qemu_fdt_setprop_string(fdt, button_pin, "pins", button_gpio);
    qemu_fdt_setprop(fdt, button_pin, "bias-pull-up", NULL, 0);
    qemu_fdt_setprop_cell(fdt, button_pin, "phandle", button_pin_phandle);

    qemu_fdt_add_subnode(fdt, "/gpio-keys");
    qemu_fdt_setprop_string(fdt, "/gpio-keys", "compatible", "gpio-keys");
    qemu_fdt_setprop_string(fdt, "/gpio-keys", "pinctrl-names", "default");
    qemu_fdt_setprop_cell(fdt, "/gpio-keys", "pinctrl-0", button_pin_phandle);
    qemu_fdt_add_subnode(fdt, button);
    qemu_fdt_setprop_string(fdt, button, "label", "pwr_button");
    qemu_fdt_setprop_cell(fdt, button, "linux,code", KEY_POWER);
    qemu_fdt_setprop_cells(fdt, button, "gpios",
                           qemu_fdt_get_phandle(fdt, gio),
                           RASPI5B_GIO_PWR_BUTTON,
                           RASPI5B_FDT_GPIO_ACTIVE_LOW);
    qemu_fdt_setprop_cell(fdt, button, "debounce-interval",
                          RASPI5B_PWR_BUTTON_DEBOUNCE_MS);

    qemu_fdt_add_subnode(fdt, "/leds");
    qemu_fdt_setprop_string(fdt, "/leds", "compatible", "gpio-leds");
    qemu_fdt_add_subnode(fdt, led);
    qemu_fdt_setprop_string(fdt, led, "label", "ACT");
    qemu_fdt_setprop_cells(fdt, led, "gpios",
                           qemu_fdt_get_phandle(fdt, gio_aon),
                           RASPI5B_AON_GPIO_ACT_LED,
                           RASPI5B_FDT_GPIO_ACTIVE_LOW);
    qemu_fdt_setprop_string(fdt, led, "default-state", "off");
    qemu_fdt_setprop_string(fdt, led, "linux,default-trigger", "mmc0");
}

/* Give @node, on the RP1's bus, the pins of @group for its function @func */
static void raspi5b_fdt_rp1_pins(void *fdt, const char *gpio,
                                 const char *node, const char *func,
                                 const char *group, bool pull_up)
{
    g_autofree char *state = g_strdup_printf("%s/%s-default-state", gpio,
                                             func);
    uint32_t phandle = qemu_fdt_alloc_phandle(fdt);

    qemu_fdt_add_subnode(fdt, state);
    qemu_fdt_setprop_string(fdt, state, "function", func);
    qemu_fdt_setprop_string(fdt, state, "groups", group);
    if (pull_up) {
        qemu_fdt_setprop(fdt, state, "bias-pull-up", NULL, 0);
    }
    qemu_fdt_setprop_cell(fdt, state, "phandle", phandle);
    qemu_fdt_setprop_cell(fdt, node, "pinctrl-0", phandle);
    qemu_fdt_setprop_string(fdt, node, "pinctrl-names", "default");
}

/*
 * The RP1 and what the board has on it, as Linux's bcm2712-rpi-5-b.dts: the
 * Ethernet PHY and the USB ports. On the 40-pin header, UART0, I2C1 and
 * SPI0 are enabled at their usual pins, as the firmware does for dtparam's
 * uart0, i2c_arm and spi, since a user cannot do so in this tree. The fan
 * is left out: the tree's thermal zone does not have its trips.
 */
static void raspi5b_fdt_rp1(void *fdt, const Raspi5bBoard *board)
{
    g_autofree char *pcie = bcm2712_fdt_node_path(fdt, BCM2712_PCIE2);
    g_autofree char *eth = rp1_fdt_peripheral_path(pcie, "ethernet",
                                                   RP1_ETH_BASE);
    g_autofree char *gpio = rp1_fdt_peripheral_path(pcie, "pinctrl",
                                                    RP1_IO_BANK_BASE);
    g_autofree char *uart0 = rp1_fdt_peripheral_path(pcie, "serial",
                                                     RP1_UART_BASE(0));
    g_autofree char *i2c1 = rp1_fdt_peripheral_path(pcie, "i2c",
                                                    RP1_I2C_BASE(1));
    g_autofree char *spi0 = rp1_fdt_peripheral_path(pcie, "spi",
                                                    rp1_spi_info[0].base);
    g_autofree char *usb0 = rp1_fdt_peripheral_path(pcie, "usb",
                                                    RP1_USB_BASE(0));
    g_autofree char *usb1 = rp1_fdt_peripheral_path(pcie, "usb",
                                                    RP1_USB_BASE(1));
    g_autofree char *mdio = g_strdup_printf("%s/mdio", eth);
    g_autofree char *phy = g_strdup_printf("%s/ethernet-phy@%u", mdio,
                                           board->phy_addr);
    uint32_t phy_phandle = qemu_fdt_alloc_phandle(fdt);
    uint32_t gpio_phandle;

    qemu_fdt_setprop_string(fdt, pcie, "status", "okay");
    rp1_fdt_populate(fdt, pcie);
    gpio_phandle = qemu_fdt_get_phandle(fdt, gpio);

    qemu_fdt_setprop_string(fdt, eth, "phy-mode", "rgmii-id");
    qemu_fdt_setprop_cell(fdt, eth, "phy-handle", phy_phandle);
    qemu_fdt_add_subnode(fdt, mdio);
    qemu_fdt_setprop_cell(fdt, mdio, "#address-cells", 1);
    qemu_fdt_setprop_cell(fdt, mdio, "#size-cells", 0);
    qemu_fdt_setprop_cells(fdt, mdio, "reset-gpios", gpio_phandle,
                           RASPI5B_RP1_GPIO_PHY_RESET,
                           RASPI5B_FDT_GPIO_ACTIVE_LOW);
    qemu_fdt_setprop_cell(fdt, mdio, "reset-delay-us", 5000);
    qemu_fdt_add_subnode(fdt, phy);
    qemu_fdt_setprop_cell(fdt, phy, "reg", board->phy_addr);
    if (board->ptp_phy) {
        qemu_fdt_setprop_cell(fdt, phy, "interrupt-parent", gpio_phandle);
        qemu_fdt_setprop_cells(fdt, phy, "interrupts",
                               RASPI_CM5_RP1_GPIO_PHY_INT,
                               RASPI5B_FDT_IRQ_LEVEL_LOW);
    }
    qemu_fdt_setprop_cell(fdt, phy, "phandle", phy_phandle);
    qemu_fdt_setprop_string(fdt, eth, "status", "okay");

    raspi5b_fdt_rp1_pins(fdt, gpio, usb0, "vbus1", "vbus1", false);
    qemu_fdt_setprop_string(fdt, usb0, "status", "okay");
    qemu_fdt_setprop_string(fdt, usb1, "status", "okay");

    raspi5b_fdt_rp1_pins(fdt, gpio, spi0, "spi0", "spi0", false);
    qemu_fdt_setprop_cells(fdt, spi0, "cs-gpios",
                           gpio_phandle, 8, RASPI5B_FDT_GPIO_ACTIVE_LOW,
                           gpio_phandle, 7, RASPI5B_FDT_GPIO_ACTIVE_LOW);
    qemu_fdt_setprop_cell(fdt, spi0, "num-cs", 2);
    qemu_fdt_setprop_string(fdt, spi0, "status", "okay");
    raspi5b_fdt_rp1_pins(fdt, gpio, i2c1, "i2c1", "i2c1_0", true);
    qemu_fdt_setprop_string(fdt, i2c1, "status", "okay");
    raspi5b_fdt_rp1_pins(fdt, gpio, uart0, "uart0", "uart0", true);
    qemu_fdt_setprop_string(fdt, uart0, "status", "okay");

    qemu_fdt_setprop_string(fdt, "/aliases", "serial0", uart0);
    qemu_fdt_setprop_string(fdt, "/aliases", "ethernet0", eth);
    qemu_fdt_setprop_string(fdt, "/aliases", "i2c1", i2c1);
    qemu_fdt_setprop_string(fdt, "/aliases", "spi0", spi0);
}

/*
 * The SD card slot on SDIO1, as the firmware's tree has it: the pull-ups
 * of the card's lines and its card detect switch, the regulators of its
 * supply and signalling voltage, and the UHS-I modes, which need the 1.8 V
 * signalling that QEMU's cards offer only with "uhs-i" set.
 */
static void raspi5b_fdt_sd_slot(void *fdt)
{
    static const char sd_pins[] =
        "emmc_cmd\0emmc_dat0\0emmc_dat1\0emmc_dat2\0emmc_dat3";
    g_autofree char *gio_aon = bcm2712_fdt_node_path(fdt, BCM2712_GIO_AON);
    g_autofree char *pinctrl = bcm2712_fdt_node_path(fdt, BCM2712_PINCTRL);
    g_autofree char *pinctrl_aon = bcm2712_fdt_node_path(fdt,
                                                         BCM2712_PINCTRL_AON);
    g_autofree char *sdio1 = bcm2712_fdt_node_path(fdt, BCM2712_SDIO1);
    g_autofree char *sd_state = g_strdup_printf(
        "%s/emmc-sd-default-state", pinctrl);
    g_autofree char *cd_state = g_strdup_printf(
        "%s/emmc-aon-cd-default-state", pinctrl_aon);
    g_autofree char *cd_pin = g_strdup_printf(
        "aon_gpio%d", RASPI5B_AON_GPIO_SD_CDET_N);
    uint32_t gio_aon_phandle = qemu_fdt_get_phandle(fdt, gio_aon);
    uint32_t sd_state_phandle = qemu_fdt_alloc_phandle(fdt);
    uint32_t cd_state_phandle = qemu_fdt_alloc_phandle(fdt);
    uint32_t io_reg_phandle = qemu_fdt_alloc_phandle(fdt);
    uint32_t vcc_reg_phandle = qemu_fdt_alloc_phandle(fdt);
    const char *io_reg = "/sd-io-1v8-reg";
    const char *vcc_reg = "/sd-vcc-reg";

    qemu_fdt_add_subnode(fdt, sd_state);
    qemu_fdt_setprop(fdt, sd_state, "pins", sd_pins, sizeof(sd_pins));
    qemu_fdt_setprop(fdt, sd_state, "bias-pull-up", NULL, 0);
    qemu_fdt_setprop_cell(fdt, sd_state, "phandle", sd_state_phandle);

    qemu_fdt_add_subnode(fdt, cd_state);
    qemu_fdt_setprop_string(fdt, cd_state, "function", "sd_card_g");
    qemu_fdt_setprop_string(fdt, cd_state, "pins", cd_pin);
    qemu_fdt_setprop(fdt, cd_state, "bias-pull-up", NULL, 0);
    qemu_fdt_setprop_cell(fdt, cd_state, "phandle", cd_state_phandle);

    /* In reverse, since libfdt adds each subnode first */
    qemu_fdt_add_subnode(fdt, vcc_reg);
    qemu_fdt_setprop_string(fdt, vcc_reg, "compatible", "regulator-fixed");
    qemu_fdt_setprop_string(fdt, vcc_reg, "regulator-name", "vcc-sd");
    qemu_fdt_setprop_cell(fdt, vcc_reg, "regulator-min-microvolt",
                          RASPI5B_FDT_SD_3V3);
    qemu_fdt_setprop_cell(fdt, vcc_reg, "regulator-max-microvolt",
                          RASPI5B_FDT_SD_3V3);
    qemu_fdt_setprop(fdt, vcc_reg, "regulator-boot-on", NULL, 0);
    qemu_fdt_setprop(fdt, vcc_reg, "enable-active-high", NULL, 0);
    qemu_fdt_setprop_cells(fdt, vcc_reg, "gpios", gio_aon_phandle,
                           RASPI5B_AON_GPIO_SD_VCC,
                           RASPI5B_FDT_GPIO_ACTIVE_HIGH);
    qemu_fdt_setprop_cell(fdt, vcc_reg, "phandle", vcc_reg_phandle);

    qemu_fdt_add_subnode(fdt, io_reg);
    qemu_fdt_setprop_string(fdt, io_reg, "compatible", "regulator-gpio");
    qemu_fdt_setprop_string(fdt, io_reg, "regulator-name", "vdd-sd-io");
    qemu_fdt_setprop_cell(fdt, io_reg, "regulator-min-microvolt",
                          RASPI5B_FDT_SD_1V8);
    qemu_fdt_setprop_cell(fdt, io_reg, "regulator-max-microvolt",
                          RASPI5B_FDT_SD_3V3);
    qemu_fdt_setprop(fdt, io_reg, "regulator-boot-on", NULL, 0);
    qemu_fdt_setprop(fdt, io_reg, "regulator-always-on", NULL, 0);
    qemu_fdt_setprop_cell(fdt, io_reg, "regulator-settling-time-us", 5000);
    qemu_fdt_setprop_cells(fdt, io_reg, "gpios", gio_aon_phandle,
                           RASPI5B_AON_GPIO_SD_IO_1V8,
                           RASPI5B_FDT_GPIO_ACTIVE_HIGH);
    qemu_fdt_setprop_cells(fdt, io_reg, "states", RASPI5B_FDT_SD_1V8, 1,
                           RASPI5B_FDT_SD_3V3, 0);
    qemu_fdt_setprop_cell(fdt, io_reg, "phandle", io_reg_phandle);

    qemu_fdt_setprop_cells(fdt, sdio1, "pinctrl-0", sd_state_phandle,
                           cd_state_phandle);
    qemu_fdt_setprop_string(fdt, sdio1, "pinctrl-names", "default");
    qemu_fdt_setprop_cell(fdt, sdio1, "vqmmc-supply", io_reg_phandle);
    qemu_fdt_setprop_cell(fdt, sdio1, "vmmc-supply", vcc_reg_phandle);
    qemu_fdt_setprop_cell(fdt, sdio1, "bus-width", 4);
    qemu_fdt_setprop(fdt, sdio1, "sd-uhs-sdr50", NULL, 0);
    qemu_fdt_setprop(fdt, sdio1, "sd-uhs-ddr50", NULL, 0);
    qemu_fdt_setprop(fdt, sdio1, "sd-uhs-sdr104", NULL, 0);
    qemu_fdt_setprop_cells(fdt, sdio1, "cd-gpios", gio_aon_phandle,
                           RASPI5B_AON_GPIO_SD_CDET_N,
                           RASPI5B_FDT_GPIO_ACTIVE_LOW);

    qemu_fdt_setprop_string(fdt, "/aliases", "mmc0", sdio1);
}

/*
 * Room left in the built-in tree for what arm_load_dtb() and
 * raspi5b_modify_dtb() add: memory, PSCI, /chosen with the command line,
 * /system. load_device_tree() leaves at least as much for a -dtb blob.
 */
#define RASPI5B_FDT_SLACK       10000

/*
 * The device tree given without -dtb: the board's own nodes, the SoC's,
 * the board's users of GPIO lines, and the console on UART10 as on the
 * firmware's tree. arm_load_dtb() adds the memory, PSCI and /chosen
 * properties, then the same fix-ups as for a -dtb blob apply.
 */
void *raspi5b_get_dtb(const struct arm_boot_info *info, int *size)
{
    Raspi5bMachineState *s = container_of(info, Raspi5bMachineState, binfo);
    char *compat[] = { (char *)s->board->compat, (char *)"brcm,bcm2712" };
    void *fdt = create_device_tree(size);

    if (!fdt) {
        return NULL;
    }
    qemu_fdt_setprop_string_array(fdt, "/", "compatible", compat,
                                  ARRAY_SIZE(compat));
    qemu_fdt_setprop_string(fdt, "/", "model", s->board->model);
    qemu_fdt_setprop_cell(fdt, "/", "#address-cells", 2);
    qemu_fdt_setprop_cell(fdt, "/", "#size-cells", 2);

    bcm2712_fdt_populate(&s->soc, fdt);
    raspi5b_fdt_gpio_users(fdt, s->soc.stepping);
    raspi5b_fdt_sd_slot(fdt);
    raspi5b_fdt_rp1(fdt, s->board);

    qemu_fdt_add_subnode(fdt, "/chosen");
    qemu_fdt_setprop_string(fdt, "/chosen", "stdout-path",
                            "serial10:115200n8");

    if (MACHINE(s)->firmware) {
        /* BL31, as the firmware's tree describes it, or a larger armstub */
        static const char psci_compat[] = "arm,psci-1.0\0arm,psci-0.2";
        uint64_t reserved = MAX(RASPI5B_ARMSTUB_RESERVED,
                                QEMU_ALIGN_UP(s->armstub_size,
                                              RASPI5B_ARMSTUB_RESERVED_ALIGN));

        qemu_fdt_add_subnode(fdt, "/psci");
        qemu_fdt_setprop(fdt, "/psci", "compatible", psci_compat,
                         sizeof(psci_compat));
        qemu_fdt_setprop_string(fdt, "/psci", "method", "smc");

        qemu_fdt_add_subnode(fdt, "/reserved-memory/atf@0");
        qemu_fdt_setprop_sized_cells(fdt, "/reserved-memory/atf@0", "reg",
                                     2, BCM2712_RAM_BASE, 2, reserved);
        qemu_fdt_setprop(fdt, "/reserved-memory/atf@0", "no-map", NULL, 0);
    }

    if (fdt_pack(fdt) < 0) {
        g_free(fdt);
        return NULL;
    }
    *size = fdt_totalsize(fdt) + RASPI5B_FDT_SLACK;
    if (fdt_open_into(fdt, fdt, *size) < 0) {
        g_free(fdt);
        return NULL;
    }
    return g_realloc(fdt, *size);
}

/*
 * The board's identity as the firmware writes it: the model name with
 * the revision of the board revision code, the serial number, and
 * /system, from which the Raspberry Pi kernel reads the revision code
 * (the serial it reads from the root's serial-number)
 */
static void raspi5b_fdt_identity(const Raspi5bMachineState *s, void *fdt)
{
    g_autofree char *model = g_strdup_printf("%s Rev 1.%u", s->board->model,
        FIELD_EX32(s->board_rev, REV_CODE, REVISION));
    g_autofree char *serial = g_strdup_printf("%016" PRIx64, s->serial);

    qemu_fdt_setprop_string(fdt, "/", "model", model);
    qemu_fdt_setprop_string(fdt, "/", "serial-number", serial);
    qemu_fdt_add_path(fdt, "/system");
    qemu_fdt_setprop_cell(fdt, "/system", "linux,revision", s->board_rev);
    qemu_fdt_setprop_u64(fdt, "/system", "linux,serial", s->serial);
    qemu_fdt_setprop_string(fdt, "/chosen", "rpi-serial64", serial);
}

/*
 * The tree's own bootargs, which arm_load_dtb() has replaced with -append
 * if there is one: none for the built-in tree
 */
static char *raspi5b_dtb_bootargs(const char *filename)
{
    g_autofree char *path = NULL;
    g_autofree void *fdt = NULL;
    const char *args;
    int size, len;

    /* The file as arm_load_dtb() found it, in the data directories too */
    path = filename ? qemu_find_file(QEMU_FILE_TYPE_BIOS, filename) : NULL;
    fdt = path ? load_device_tree(path, &size) : NULL;
    if (!fdt) {
        return NULL;
    }
    args = fdt_getprop(fdt, fdt_path_offset(fdt, "/chosen"), "bootargs",
                       &len);
    if (!args || len < 2 || args[len - 1]) {
        return NULL;
    }
    return g_strdup(args);
}

/*
 * The kernel command line as the firmware builds it: the tree's bootargs,
 * the arguments the firmware adds for the board (the Ethernet address it
 * reports, and where the VideoCore's memory lies), then cmdline.txt,
 * whose part -append plays, each part set off by two spaces as the
 * firmware sets them. It adds no NUMA arguments, which follow how the
 * SDRAM's banks are mapped (see docs/system/arm/raspi5b.rst).
 */
static void raspi5b_fdt_bootargs(const Raspi5bMachineState *s, void *fdt,
                                 const char *dtb_filename)
{
    g_autofree char *base = raspi5b_dtb_bootargs(dtb_filename);
    const char *append = MACHINE(s)->kernel_cmdline;
    const uint8_t *mac = s->soc.property.parent_obj.macaddr.a;
    g_autoptr(GString) args = g_string_new(base);

    if (args->len) {
        g_string_append(args, "  ");
    }
    g_string_append_printf(args,
        "smsc95xx.macaddr=%02X:%02X:%02X:%02X:%02X:%02X "
        "vc_mem.mem_base=0x%x vc_mem.mem_size=0x%x",
        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
        BCM2712_VC_RAM_BASE, (unsigned)BCM2712_VC_RAM_WINDOW);
    if (append && *append) {
        g_string_append_printf(args, "  %s", append);
    }
    qemu_fdt_setprop_string(fdt, "/chosen", "bootargs", args->str);
}

/* A string property of /chosen, unless the tree has one of that name */
static void raspi5b_fdt_chosen_default(void *fdt, const char *name,
                                       const char *value)
{
    if (!fdt_getprop(fdt, fdt_path_offset(fdt, "/chosen"), name, NULL)) {
        qemu_fdt_setprop_string(fdt, "/chosen", name, value);
    }
}

/*
 * /chosen as the firmware fills it in, beyond bootargs: entropy for the
 * kernel, the boot the bootloader made, the power supply, and the
 * config.txt prefixes, at their defaults unless the tree has them (as a
 * host that evaluated config.txt for the boot writes them)
 */
static void raspi5b_fdt_chosen(const Raspi5bMachineState *s, void *fdt,
                               uint64_t ram_size)
{
    uint8_t rng_seed[RASPI5B_RNG_SEED_SIZE];
    uint64_t kaslr_seed;
    uint32_t rsts, partition;
    uint8_t count;

    qemu_guest_getrandom_nofail(&kaslr_seed, sizeof(kaslr_seed));
    qemu_guest_getrandom_nofail(rng_seed, sizeof(rng_seed));
    qemu_fdt_setprop_u64(fdt, "/chosen", "kaslr-seed", kaslr_seed);
    qemu_fdt_setprop(fdt, "/chosen", "rng-seed", rng_seed, sizeof(rng_seed));

    raspi5b_boot_values(s, &rsts, &partition, &count);
    qemu_fdt_add_path(fdt, "/chosen/bootloader");
    qemu_fdt_setprop_cell(fdt, "/chosen/bootloader", "boot-mode",
                          RASPI5B_BOOT_MODE_RPIBOOT);
    qemu_fdt_setprop_cell(fdt, "/chosen/bootloader", "partition", partition);
    qemu_fdt_setprop_cell(fdt, "/chosen/bootloader", "rsts", rsts);
    /* The reboot flags a reset left, which raspi5b_bootloader() takes */
    qemu_fdt_setprop_cell(fdt, "/chosen/bootloader", "tryboot",
        !!(s->soc.property.reboot_flags & BCM2712_REBOOT_FLAG_TRYBOOT));
    /* No USB, network, tryboot, RAM disk, NVMe or secure boot */
    qemu_fdt_setprop_cell(fdt, "/chosen/bootloader", "capabilities", 0);
    qemu_fdt_setprop_cell(fdt, "/chosen/bootloader", "arg1", 0);
    qemu_fdt_setprop_cell(fdt, "/chosen/bootloader", "count", count);

    qemu_fdt_add_path(fdt, "/chosen/power");
    qemu_fdt_setprop_cell(fdt, "/chosen/power", "max_current",
                          RASPI5B_PSU_MAX_CURRENT);
    /* Enabled for a supply that claims 5 A */
    qemu_fdt_setprop_cell(fdt, "/chosen/power", "usb_max_current_enable",
                          RASPI5B_PSU_MAX_CURRENT >= 5000);
    qemu_fdt_setprop_cell(fdt, "/chosen/power", "usb_over_current_detected",
                          0);
    qemu_fdt_setprop_cell(fdt, "/chosen/power", "power_reset", 0);

    raspi5b_fdt_chosen_default(fdt, "os_prefix", "");
    raspi5b_fdt_chosen_default(fdt, "overlay_prefix", "overlays/");
    qemu_fdt_setprop_cell(fdt, "/chosen", "rpi-sdram-size-gbit",
                          ram_size / (GiB / 8));
}

/*
 * A CMA pool sized in one cell, as the firmware's tree has it, gets the
 * parent's two, as the firmware writes it: Linux warns that the firmware
 * is out of date otherwise
 */
static void raspi5b_fdt_cma(void *fdt)
{
    const char *path = "/reserved-memory/linux,cma";
    int node = fdt_path_offset(fdt, path);
    const fdt32_t *size;
    int len, cells;

    if (node < 0) {
        return;
    }
    size = fdt_getprop(fdt, node, "size", &len);
    cells = fdt_size_cells(fdt, fdt_parent_offset(fdt, node));
    if (size && len == sizeof(*size) && cells == 2) {
        qemu_fdt_setprop_u64(fdt, path, "size", fdt32_to_cpu(*size));
    }
}

/*
 * Point the tree's bootloader-config node at the copy of the configuration
 * and enable it, as the firmware does once it has made the copy
 */
static void raspi5b_fdt_blconfig(void *fdt)
{
    g_auto(GStrv) paths = qemu_fdt_node_path(fdt, NULL,
                                             "raspberrypi,bootloader-config",
                                             &error_fatal);
    size_t size = sizeof(raspi5b_blconfig) - 1;

    if (!paths[0]) {
        return;
    }
    rom_add_blob_fixed("blconfig", raspi5b_blconfig, size,
                       RASPI5B_BLCONFIG_ADDR);
    for (char **path = paths; *path; path++) {
        int parent = fdt_parent_offset(fdt, fdt_path_offset(fdt, *path));

        if (qemu_fdt_setprop_sized_cells(fdt, *path, "reg",
                                         fdt_address_cells(fdt, parent),
                                         RASPI5B_BLCONFIG_ADDR,
                                         fdt_size_cells(fdt, parent),
                                         size) < 0) {
            /* A parent with cells of another size: the node stays as it is */
            warn_report("raspi5b: cannot set %s's reg", *path);
            continue;
        }
        qemu_fdt_setprop_string(fdt, *path, "status", "okay");
    }
}

/* The board's Ethernet address, which the command line carries too */
static void raspi5b_fdt_mac(const Raspi5bMachineState *s, void *fdt)
{
    const char *path = fdt_get_alias(fdt, "ethernet0");

    if (path && fdt_path_offset(fdt, path) >= 0) {
        g_autofree char *node = g_strdup(path);

        qemu_fdt_setprop(fdt, node, "local-mac-address",
                         s->soc.property.parent_obj.macaddr.a,
                         sizeof(s->soc.property.parent_obj.macaddr.a));
    }
}

/*
 * A tree for the other stepping boots, but with UART10's interrupt and pin
 * settings that go nowhere: say so
 */
static void raspi5b_check_stepping(BCM2712Stepping stepping, const void *fdt)
{
    const char *other = stepping == BCM2712_D0 ? "brcm,bcm2712c0-pinctrl"
                                               : "brcm,bcm2712d0-pinctrl";

    if (fdt_node_offset_by_compatible(fdt, -1, other) >= 0) {
        warn_report("the device tree is for the BCM2712's %s stepping, "
                    "not soc-stepping=%s",
                    raspi5b_steppings[!stepping],
                    raspi5b_steppings[stepping]);
    }
}

/*
 * What the firmware changes in the tree before it starts the OS, for any
 * tree: the built-in one (see raspi5b_get_dtb()) or a -dtb blob. The rest
 * of the model's own changes follow: RAM, CPUs and unmodelled devices.
 */
void raspi5b_modify_dtb(const struct arm_boot_info *info, void *fdt)
{
    const Raspi5bMachineState *s =
        container_of(info, Raspi5bMachineState, binfo);

    raspi5b_check_stepping(s->stepping, fdt);
    raspi5b_fdt_identity(s, fdt);
    raspi5b_fdt_bootargs(s, fdt, info->dtb_filename);
    raspi5b_fdt_chosen(s, fdt, info->ram_size);
    raspi5b_fdt_cma(fdt);
    raspi5b_fdt_blconfig(fdt);
    raspi5b_fdt_mac(s, fdt);

    raspi5b_fdt_memory(fdt, info->ram_size);
    raspi5b_fdt_fail_absent_cpus(fdt, s->parent_obj.smp.cpus);

    /* No match yields an empty list; errors mean a corrupt blob */
    for (int i = 0; i < ARRAY_SIZE(raspi5b_unmodelled_compatibles); i++) {
        const char *compat = raspi5b_unmodelled_compatibles[i];
        g_auto(GStrv) paths = qemu_fdt_node_path(fdt, NULL, compat,
                                                 &error_fatal);

        for (char **path = paths; *path; path++) {
            qemu_fdt_setprop_string(fdt, *path, "status", "disabled");
        }
    }
}
