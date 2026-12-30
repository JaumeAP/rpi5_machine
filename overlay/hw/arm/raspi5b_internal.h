/*
 * Raspberry Pi 5 Model B: what the board (raspi5b.c) and its device tree
 * (raspi5b_fdt.c) share
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_RASPI5B_INTERNAL_H
#define HW_ARM_RASPI5B_INTERNAL_H

#include "hw/arm/bcm2712.h"
#include "hw/arm/boot.h"
#include "hw/core/boards.h"
#include "hw/core/registerfields.h"
#include "hw/misc/rp1.h"
#include "hw/net/bcm54210pe.h"

#define TYPE_RASPI5B_MACHINE MACHINE_TYPE_NAME("raspi5b")
#define TYPE_RASPI_CM5_MACHINE MACHINE_TYPE_NAME("raspi-cm5")
OBJECT_DECLARE_SIMPLE_TYPE(Raspi5bMachineState, RASPI5B_MACHINE)

/* In what the boards with this SoC and an RP1 differ */
typedef struct Raspi5bBoard {
    const char *model;
    const char *compat;             /* and the SoC's */
    uint8_t rev_type;               /* in the revision code */
    uint8_t phy_addr;
    bool ptp_phy;                   /* a BCM54210PE; else the MAC model's */
} Raspi5bBoard;

struct Raspi5bMachineState {
    /*< private >*/
    MachineState parent_obj;

    /*< public >*/
    BCM2712State soc;
    RP1State rp1;
    const Raspi5bBoard *board;
    BCM54210PEState phy;            /* if the board has one */
    struct arm_boot_info binfo;
    uint32_t board_rev;
    uint64_t serial;
    uint64_t dtb_addr;
    /* Whether dtb-address was given at all: 0 is an address like any other */
    bool dtb_addr_set;
    /* device_tree_end=: where the firmware's device tree must end by */
    uint64_t dtb_end;
    bool dtb_end_set;
    /* kernel_address=: where the firmware loads the kernel */
    uint64_t kernel_addr;
    bool kernel_addr_set;
    /* The size of the image -bios loaded, which the built-in tree reserves */
    uint64_t armstub_size;
    bool secure;
    BCM2712Stepping stepping;
    bool builtin_dtb;
    bool host_speed;
    double speed_ratio;             /* 0: timed at start-up, or none in use */
    bool pcie2_preinit;
    /*
     * The firmware's boot count: boots since power-on, in 8 bits, which it
     * keeps in a register a reset leaves alone
     */
    uint8_t boot_count;
    /*
     * The rest of what a reset leaves for the boot it starts, when given
     * for the first boot (see raspi5b_carry_reset()): the reset status
     * and the firmware's reboot flags
     */
    uint32_t reset_status;
    bool reset_status_set;
    uint32_t reboot_flags;
    /* The partition the boot's files come from, when given */
    uint32_t boot_partition;
    bool boot_partition_set;

    /*
     * The power button, which system_powerdown presses for a moment: its
     * line, and the timer that releases it
     */
    Notifier powerdown;
    qemu_irq pwr_button;
    QEMUTimer *pwr_button_release;
};

/*
 * The board's use of the SoC's GPIO lines, from the firmware's device
 * tree. The power button pulls GIO 20 (PWR_GPIO) low while pressed; AON
 * GPIO 9 lights the green activity LED while driven low. Both lines are
 * pulled up. So is AON GPIO 5 (SD_CDET_N), which the SD card slot's
 * switch pulls low while a card is in; AON GPIO 4 switches the card's
 * supply on, and AON GPIO 3 its signalling from 3.3 V to 1.8 V. The
 * firmware leaves the supply on for the OS, so AON GPIO 4 is held high
 * until the guest drives it.
 */
#define RASPI5B_GIO_PWR_BUTTON          20
#define RASPI5B_AON_GPIO_SD_IO_1V8      3
#define RASPI5B_AON_GPIO_SD_VCC         4
#define RASPI5B_AON_GPIO_SD_CDET_N      5
#define RASPI5B_AON_GPIO_ACT_LED        9

/* RP1's GPIO that resets the Ethernet PHY */
#define RASPI5B_RP1_GPIO_PHY_RESET  32
/* The CM5's PHY interrupt, active low (bcm2712-rpi-cm5.dtsi) */
#define RASPI_CM5_RP1_GPIO_PHY_INT  37

/*
 * system_powerdown presses the power button for a moment. Linux reports
 * KEY_POWER once the line has stayed low for the debounce interval, and
 * systemd-logind then powers off; the press outlasts the interval with
 * room to spare for a busy guest.
 */
#define RASPI5B_PWR_BUTTON_DEBOUNCE_MS  50
#define RASPI5B_PWR_BUTTON_PRESS_MS     200

/*
 * "New-style" board revision code, see
 * https://www.raspberrypi.com/documentation/computers/raspberry-pi.html
 */
FIELD(REV_CODE, REVISION,       0, 4)
FIELD(REV_CODE, TYPE,           4, 8)
FIELD(REV_CODE, PROCESSOR,     12, 4)
FIELD(REV_CODE, MANUFACTURER,  16, 4)
FIELD(REV_CODE, MEMORY_SIZE,   20, 3)
FIELD(REV_CODE, STYLE,         23, 1)

/* The steppings' names, for "soc-stepping=" */
extern const char *const raspi5b_steppings[BCM2712_NUM_STEPPINGS];

/* What the firmware reports about the boot it is making */
void raspi5b_boot_values(const Raspi5bMachineState *s, uint32_t *rsts,
                         uint32_t *partition, uint8_t *count);

/* The hooks of struct arm_boot_info, for the built-in tree and any tree */
void *raspi5b_get_dtb(const struct arm_boot_info *info, int *size);
void raspi5b_modify_dtb(const struct arm_boot_info *info, void *fdt);

#endif /* HW_ARM_RASPI5B_INTERNAL_H */
