/*
 * Raspberry Pi 5 Model B
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Boot model: on real hardware the VideoCore firmware loads TF-A BL31 at
 * physical address 0 and enters the OS at EL2, with BL31 providing PSCI
 * over SMC. By default this machine reproduces that contract with QEMU's
 * built-in PSCI emulation and hides EL3 from the guest (and EL2 as well with
 * the hvf accelerator, which starts the guest at EL1), loading the kernel
 * and device tree where the firmware does and entering the kernel from a
 * stub at address 0, as the firmware's own armstub does; "secure=on"
 * exposes EL3 (and the GIC Security Extensions) so the guest may bring
 * its own secure firmware instead: an image that owns EL3 from reset
 * (-kernel), or the BL31 the firmware would load (-bios), which the
 * machine hands the kernel and device tree the way the firmware does.
 *
 * raspi-cm5 is the same for a Compute Module 5 Lite on its IO Board, which
 * differs in the Ethernet PHY: a BCM54210PE, with IEEE 1588 hardware.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/guest-random.h"
#include "qemu/host-utils.h"
#include "qemu/range.h"
#include "qemu/target-info.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "qapi/qapi-builtin-type-infos.h"
#include "qapi/visitor.h"
#include "hw/arm/raspi5b_speed.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/display/i2c-ddc.h"
#include "hw/misc/led.h"
#include "net/net.h"
#include "hw/pci/pci_bridge.h"
#include "hw/sd/sd.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "system/blockdev.h"
#include "system/hvf.h"
#include "system/kvm.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/system.h"
#include "elf.h"
#include <libfdt.h>
#include "raspi5b_internal.h"

/* An obviously made-up serial number, overridden with "serial=" */
#define RASPI5B_DEFAULT_SERIAL  0x0123456789abcdefULL

/* The CM5's clk_sys, the MAC's pclk, from which it divides the MDIO clock */
#define RASPI_CM5_GEM_PCLK_HZ           200000000

/* The power LED on RP1's GPIO 44, lit when the line is low */
#define RASPI5B_RP1_GPIO_PWR_LED        44
/* RP1's UART0, on GPIO 14 and 15 of the header; the others follow */
#define RASPI5B_RP1_UART_SERIAL         2

/* A monitor's EDID answers at this address on its HDMI port's DDC bus */
#define RASPI5B_DDC_EDID_ADDR           0x50

/*
 * The machine lays out what it loads as the firmware does, with -bios
 * (what the firmware runs at EL3, config.txt's "armstub=", TF-A BL31 on a
 * stock Pi 5, at address 0) or with the firmware's own armstub: the kernel
 * at "kernel-address" (kernel_address=), by default the firmware's
 * kernel_address for 64-bit kernels plus an Image's text_offset, and above
 * it the initrd and the device tree, unless "dtb-address"
 * (device_tree_address=) places the tree; "dtb-end" (device_tree_end=)
 * bounds it. Everything stays in the first GiB, below the VideoCore's
 * memory.
 */
#define RASPI5B_KERNEL_ADDR     0x200000

/*
 * The firmware's own armstub, which stands in for BL31 without -bios:
 * x0 = the device tree, x1-x3 = 0, then a branch to the kernel, whose
 * addresses follow the code
 */
static const uint32_t raspi5b_builtin_stub[] = {
    0x580000c0,     /* ldr x0, 0x18 */
    0xaa1f03e1,     /* mov x1, xzr */
    0xaa1f03e2,     /* mov x2, xzr */
    0xaa1f03e3,     /* mov x3, xzr */
    0x58000084,     /* ldr x4, 0x20 */
    0xd61f0080,     /* br x4 */
};
#define RASPI5B_BUILTIN_STUB_DTB        0x18
#define RASPI5B_BUILTIN_STUB_KERNEL     0x20
#define RASPI5B_BUILTIN_STUB_SIZE       0x28

/* The lowest address for the initrd and the device tree, as for -kernel */
#define RASPI5B_INITRD_ADDR     (128 * MiB)

/*
 * The header the firmware looks for in an armstub (TF-A's
 * plat/rpi/common/aarch64/armstub8_header.S): when the magic is there, it
 * clears it and fills in the device tree and kernel addresses.
 */
#define RASPI5B_ARMSTUB_MAGIC           0x5afe570b
#define RASPI5B_ARMSTUB_MAGIC_OFFSET    0xf0
#define RASPI5B_ARMSTUB_DTB_OFFSET      0xf8
#define RASPI5B_ARMSTUB_KERNEL_OFFSET   0xfc

/*
 * The arm64 Linux Image header: text_offset, image_size and magic. Before
 * Linux 3.17, image_size is 0 and text_offset 0x80000, in the kernel's
 * byte order (Documentation/arch/arm64/booting.rst).
 */
#define RASPI5B_IMAGE_TEXT_OFFSET       8
#define RASPI5B_IMAGE_SIZE              16
#define RASPI5B_IMAGE_MAGIC             56
#define RASPI5B_IMAGE_OLD_TEXT_OFFSET   0x80000

/* PM_RSTS carries the partition the OS asked for in bits 0, 2, .. 10 */
#define RASPI5B_RSTS_PARTITION_BITS     6

#define REV_TYPE_5B             0x17
#define REV_TYPE_CM5_LITE       0x1a
#define REV_PROCESSOR_BCM2712   4
#define REV_MANUFACTURER_SONY   0

/*
 * The MDIO address of the PHY is what tells a BCM54210PE from the Pi 5's
 * BCM54213PE, which has the same ID: Linux takes the one at 0 to have the
 * PTP hardware.
 */
static const Raspi5bBoard raspi5b_board = {
    .model = "Raspberry Pi 5 Model B",
    .compat = "raspberrypi,5-model-b",
    .rev_type = REV_TYPE_5B,
    .phy_addr = 1,
};

static const Raspi5bBoard raspi_cm5_board = {
    .model = "Raspberry Pi Compute Module 5 Lite",
    .compat = "raspberrypi,5-compute-module",
    .rev_type = REV_TYPE_CM5_LITE,
    .phy_addr = 0,
    .ptp_phy = true,
};

/* Boards with a D0 are revision 1.1, those with a C1 1.0 */
static uint32_t raspi5b_board_rev(uint64_t ram_size, BCM2712Stepping stepping,
                                  uint32_t type)
{
    uint32_t rev = 0;

    rev = FIELD_DP32(rev, REV_CODE, REVISION, stepping == BCM2712_D0);
    rev = FIELD_DP32(rev, REV_CODE, TYPE, type);
    rev = FIELD_DP32(rev, REV_CODE, PROCESSOR, REV_PROCESSOR_BCM2712);
    rev = FIELD_DP32(rev, REV_CODE, MANUFACTURER, REV_MANUFACTURER_SONY);
    /* Encoded as log2(size / 256 MiB) */
    rev = FIELD_DP32(rev, REV_CODE, MEMORY_SIZE, ctz64(ram_size / (256 * MiB)));
    rev = FIELD_DP32(rev, REV_CODE, STYLE, 1);
    return rev;
}

const char *const raspi5b_steppings[BCM2712_NUM_STEPPINGS] = {
    [BCM2712_C1] = "c1",
    [BCM2712_D0] = "d0",
};

/* The partition the OS asked the next boot for, which PM_RSTS carries */
static uint32_t raspi5b_rsts_partition(uint32_t rsts)
{
    uint32_t partition = 0;

    for (int i = 0; i < RASPI5B_RSTS_PARTITION_BITS; i++) {
        partition = deposit32(partition, i, 1, extract32(rsts, 2 * i, 1));
    }
    return partition;
}

/*
 * What the firmware reports about the boot it is making, which it writes
 * afresh each time: the reset status it found, the partition it boots
 * from, and the boot's number since power-on. The files QEMU supplies
 * come from the partition boot-partition names, if it names one, and
 * otherwise stand for the one the OS asked for (0 at power-on).
 */
void raspi5b_boot_values(const Raspi5bMachineState *s, uint32_t *rsts,
                         uint32_t *partition, uint8_t *count)
{
    *rsts = s->soc.pm.rsts;
    *partition = s->boot_partition_set ? s->boot_partition
                                       : raspi5b_rsts_partition(*rsts);
    *count = s->boot_count + 1;
}

/*
 * What the bootloader does for each boot. It counts the boot, with a
 * device tree or without, and takes the reboot flags the last boot left
 * in the firmware, which are for this boot only. QEMU copies the same
 * tree back into memory at every reset, where the firmware writes a new
 * one for each boot: bring the values that change from boot to boot up
 * to date first, including a new KASLR seed (QEMU renews rng-seed
 * itself). Registered before the ROMs' own reset, so the boot the reset
 * starts sees them.
 */
static void raspi5b_bootloader(void *opaque)
{
    Raspi5bMachineState *s = opaque;
    AddressSpace *as = arm_boot_address_space(&s->soc.cpu[0], &s->binfo);
    uint32_t reboot_flags = s->soc.property.reboot_flags;
    void *fdt;
    int node;
    uint64_t kaslr_seed;
    uint32_t rsts, partition;
    uint8_t count;

    raspi5b_boot_values(s, &rsts, &partition, &count);
    s->boot_count = count;
    s->soc.property.reboot_flags = 0;
    /* arm_load_dtb() has left the tree here if it loaded one */
    if (!MACHINE(s)->fdt) {
        return;
    }
    fdt = rom_ptr_for_as(as, s->binfo.dtb_start, sizeof(struct fdt_header));
    if (!fdt || fdt_check_header(fdt) ||
        !rom_ptr_for_as(as, s->binfo.dtb_start, fdt_totalsize(fdt))) {
        return;
    }
    node = fdt_path_offset(fdt, "/chosen/bootloader");
    if (node >= 0) {
        fdt_setprop_inplace_u32(fdt, node, "rsts", rsts);
        fdt_setprop_inplace_u32(fdt, node, "partition", partition);
        fdt_setprop_inplace_u32(fdt, node, "count", count);
        fdt_setprop_inplace_u32(fdt, node, "tryboot",
                                !!(reboot_flags & BCM2712_REBOOT_FLAG_TRYBOOT));
    }
    qemu_guest_getrandom_nofail(&kaslr_seed, sizeof(kaslr_seed));
    fdt_setprop_inplace_u64(fdt, fdt_path_offset(fdt, "/chosen"),
                            "kaslr-seed", kaslr_seed);
}

static bool raspi5b_pwr_button_needed(void *opaque)
{
    Raspi5bMachineState *s = opaque;

    return timer_pending(s->pwr_button_release);
}

/* A press in progress: when the button comes back up */
static const VMStateDescription vmstate_raspi5b_pwr_button = {
    .name = "raspi5b/pwr-button",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = raspi5b_pwr_button_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(pwr_button_release, Raspi5bMachineState),
        VMSTATE_END_OF_LIST()
    },
};

/* Without the subsection, no press is in progress */
static int raspi5b_pre_load(void *opaque)
{
    Raspi5bMachineState *s = opaque;

    timer_del(s->pwr_button_release);
    return 0;
}

/*
 * The boot count outlives resets, so it moves with the machine, and so
 * does a press of the power button; the level of its line moves with
 * GIO
 */
static const VMStateDescription vmstate_raspi5b = {
    .name = "raspi5b",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_load = raspi5b_pre_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(boot_count, Raspi5bMachineState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_raspi5b_pwr_button,
        NULL
    },
};

static void raspi5b_cpu_reset(void *opaque)
{
    cpu_reset(CPU(opaque));
}

static bool raspi5b_is_elf(const char *filename)
{
    uint8_t ident[SELFMAG];
    int fd = open(filename, O_RDONLY | O_BINARY);
    bool elf;

    if (fd < 0) {
        /* load_elf_as() reports it */
        return true;
    }
    elf = read(fd, ident, sizeof(ident)) == sizeof(ident) &&
          !memcmp(ident, ELFMAG, SELFMAG);
    close(fd);
    return elf;
}

/*
 * Load a 64-bit kernel where the firmware does: an ELF at its own
 * addresses, anything else, such as a Linux Image (gzipped or not), at
 * @addr, the kernel_address the configuration gives (@exact) or else
 * RASPI5B_KERNEL_ADDR plus the Image's text_offset. Returns the entry
 * point, and in *start and *end the memory the kernel uses, which for an
 * Image includes the BSS its header declares. An Image whose header takes
 * it past the VideoCore's memory is refused, and so is an ELF whose entry
 * point, where the armstub jumps, lies outside every segment it loads.
 */
static hwaddr raspi5b_load_kernel(const char *filename, AddressSpace *as,
                                  hwaddr addr, bool exact,
                                  hwaddr *start, hwaddr *end)
{
    g_autofree uint8_t *buffer = NULL;
    uint64_t entry, low, high, used;
    ssize_t size;

    /*
     * Only a file that starts as an ELF does is one: load_elf_as() fails,
     * rather than answering ELF_LOAD_NOT_ELF, for a file shorter than the
     * ELF identification, which a raw image may well be
     */
    size = raspi5b_is_elf(filename) ?
           load_elf_as(filename, NULL, NULL, NULL, &entry, &low, &high, NULL,
                       ELFDATA2LSB, EM_AARCH64, 1, 0, as) :
           ELF_LOAD_NOT_ELF;
    if (size > 0) {
        /*
         * The segments may leave gaps between low and high; they are the
         * only ROMs yet, so a ROM at the entry point is one of them
         */
        if (!rom_ptr_for_as(as, entry, 4)) {
            error_report("could not load kernel '%s': its entry point "
                         "0x%" PRIx64 " lies outside every segment it loads",
                         filename, entry);
            exit(EXIT_FAILURE);
        }
        *start = low;
        *end = high;
        return entry;
    }
    if (size != ELF_LOAD_NOT_ELF) {
        error_report("could not load kernel '%s': %s", filename,
                     load_elf_strerror(size));
        exit(EXIT_FAILURE);
    }

    size = load_image_gzipped_buffer(filename,
                                     LOAD_IMAGE_MAX_DECOMPRESSED_BYTES,
                                     &buffer);
    if (size < 0) {
        gsize len;

        if (!g_file_get_contents(filename, (char **)&buffer, &len, NULL)) {
            error_report("could not load kernel '%s'", filename);
            exit(EXIT_FAILURE);
        }
        size = len;
    }

    used = size;
    if (size >= RASPI5B_IMAGE_MAGIC + 4 &&
        !memcmp(buffer + RASPI5B_IMAGE_MAGIC, "ARM\x64", 4)) {
        uint64_t text_offset = ldq_le_p(buffer + RASPI5B_IMAGE_TEXT_OFFSET);
        uint64_t image_size = ldq_le_p(buffer + RASPI5B_IMAGE_SIZE);

        if (exact) {
            /*
             * kernel_address= is where the image goes, header or not.
             * Unverified (PLAN.md P28): that the firmware adds no
             * text_offset to it
             */
            text_offset = 0;
        } else if (!image_size) {
            /* Linux before 3.17, whatever byte order the field is in */
            text_offset = RASPI5B_IMAGE_OLD_TEXT_OFFSET;
        }
        used = MAX(image_size, size);
        /* Subtracting, as a header's values could wrap a sum around */
        if (text_offset > BCM2712_VC_RAM_BASE - addr ||
            used > BCM2712_VC_RAM_BASE - addr - text_offset) {
            error_report("could not load kernel '%s' at 0x%" HWADDR_PRIx
                         ": its text_offset 0x%" PRIx64 " and size 0x%"
                         PRIx64 " take it past 0x%x, where the VideoCore's "
                         "memory starts", filename, addr, text_offset, used,
                         BCM2712_VC_RAM_BASE);
            exit(EXIT_FAILURE);
        }
        addr += text_offset;
    }
    rom_add_blob_fixed_as(filename, buffer, size, addr, as);
    *start = addr;
    *end = addr + used;
    return addr;
}

/*
 * -bios lays out what it loads as the firmware does, but the armstub's
 * size, a kernel's addresses and dtb-address (device_tree_address=) can
 * still make two of them meet: refuse that, rather than load one over the
 * other or let a kernel clear the device tree with its BSS. @a lies from
 * @a_start to @a_end, @b from @b_start to @b_end.
 */
static void raspi5b_check_overlap(const char *a, hwaddr a_start, hwaddr a_end,
                                  const char *b, hwaddr b_start, hwaddr b_end)
{
    if (a_end > a_start && b_end > b_start &&
        ranges_overlap(a_start, a_end - a_start, b_start, b_end - b_start)) {
        error_report("the %s at 0x%" HWADDR_PRIx "-0x%" HWADDR_PRIx
                     " overlaps the %s at 0x%" HWADDR_PRIx "-0x%" HWADDR_PRIx,
                     a, a_start, a_end - 1, b, b_start, b_end - 1);
        exit(EXIT_FAILURE);
    }
}

/*
 * Everything -bios loads stays below the VideoCore's memory, as the
 * firmware keeps it; this also keeps the addresses written into the
 * armstub in 32 bits. @end is where the last of it ends.
 */
static void raspi5b_check_fits(hwaddr end)
{
    if (end > BCM2712_VC_RAM_BASE) {
        error_report("the armstub, kernel, initrd and device tree must fit "
                     "below 0x%x, where the VideoCore's memory starts",
                     BCM2712_VC_RAM_BASE);
        exit(EXIT_FAILURE);
    }
}

/*
 * Load the kernel, initrd and device tree where the firmware puts them,
 * above the armstub at address 0, which ends at @stub_end. Returns the
 * kernel's entry point, and in *dtb the device tree's address (0 without
 * a tree).
 */
static hwaddr raspi5b_load_as_firmware(Raspi5bMachineState *s,
                                       MachineState *machine,
                                       hwaddr stub_end, hwaddr *dtb)
{
    ARMCPU *cpu = &s->soc.cpu[0];
    AddressSpace *as = arm_boot_address_space(cpu, &s->binfo);
    hwaddr kernel = RASPI5B_KERNEL_ADDR, next = RASPI5B_INITRD_ADDR;
    hwaddr kernel_start = 0, kernel_end = 0;

    *dtb = 0;
    if (machine->kernel_filename) {
        kernel = raspi5b_load_kernel(machine->kernel_filename, as,
                                     s->kernel_addr_set ? s->kernel_addr :
                                     RASPI5B_KERNEL_ADDR,
                                     s->kernel_addr_set,
                                     &kernel_start, &kernel_end);
        raspi5b_check_fits(kernel_end);
        raspi5b_check_overlap("kernel", kernel_start, kernel_end,
                              "armstub", BCM2712_RAM_BASE, stub_end);
        next = MAX(next, kernel_end);
    }
    if (machine->initrd_filename) {
        ssize_t initrd_size;

        next = QEMU_ALIGN_UP(next, 4 * KiB);
        initrd_size = load_ramdisk_as(machine->initrd_filename, next,
                                      BCM2712_VC_RAM_BASE - next, as);
        if (initrd_size < 0) {
            initrd_size = load_image_targphys_as(machine->initrd_filename,
                                                 next,
                                                 BCM2712_VC_RAM_BASE - next,
                                                 as, &error_fatal);
        }
        s->binfo.initrd_start = next;
        s->binfo.initrd_size = initrd_size;
        next += initrd_size;
        raspi5b_check_overlap("initrd", s->binfo.initrd_start, next,
                              "armstub", BCM2712_RAM_BASE, stub_end);
    }
    if (s->binfo.dtb_filename || s->binfo.get_dtb) {
        int dtb_size;

        /* As for -kernel: the kernel maps the tree's 2 MiB block early */
        *dtb = s->dtb_addr_set ? s->dtb_addr : QEMU_ALIGN_UP(next, 2 * MiB);
        s->binfo.dtb_start = *dtb;
        dtb_size = arm_load_dtb(*dtb, &s->binfo, 0, as, machine, cpu);
        if (dtb_size < 0) {
            exit(EXIT_FAILURE);
        }
        /* device_tree_end: the firmware writes no tree past it */
        if (s->dtb_end_set &&
            (*dtb >= s->dtb_end || dtb_size > s->dtb_end - *dtb)) {
            error_report("the device tree at 0x%" HWADDR_PRIx " is 0x%x "
                         "bytes, past dtb-end 0x%" PRIx64,
                         *dtb, dtb_size, s->dtb_end);
            exit(EXIT_FAILURE);
        }
        raspi5b_check_overlap("device tree", *dtb, *dtb + dtb_size,
                              "armstub", BCM2712_RAM_BASE, stub_end);
        raspi5b_check_overlap("device tree", *dtb, *dtb + dtb_size,
                              "kernel", kernel_start, kernel_end);
        raspi5b_check_overlap("device tree", *dtb, *dtb + dtb_size,
                              "initrd", s->binfo.initrd_start,
                              s->binfo.initrd_start + s->binfo.initrd_size);
        next = MAX(next, *dtb + dtb_size);
    }
    raspi5b_check_fits(next);
    return kernel;
}

/*
 * -bios: load the armstub at address 0, the kernel, initrd and device
 * tree where the firmware puts them, and tell the armstub where they are
 * through its header. Every core starts in the armstub at EL3, as when
 * the firmware releases them.
 */
static void raspi5b_boot_armstub(Raspi5bMachineState *s,
                                 MachineState *machine)
{
    AddressSpace *as = arm_boot_address_space(&s->soc.cpu[0], &s->binfo);
    g_autofree char *filename = qemu_find_file(QEMU_FILE_TYPE_BIOS,
                                               machine->firmware);
    g_autofree uint8_t *stub = NULL;
    hwaddr kernel, dtb, stub_end;
    gsize size;

    if (!filename ||
        !g_file_get_contents(filename, (char **)&stub, &size, NULL)) {
        error_report("could not load the armstub '%s'", machine->firmware);
        exit(EXIT_FAILURE);
    }
    stub_end = BCM2712_RAM_BASE + size;
    raspi5b_check_fits(stub_end);
    s->armstub_size = size;

    kernel = raspi5b_load_as_firmware(s, machine, stub_end, &dtb);

    if (size >= RASPI5B_ARMSTUB_KERNEL_OFFSET + 4 &&
        ldl_le_p(stub + RASPI5B_ARMSTUB_MAGIC_OFFSET) ==
        RASPI5B_ARMSTUB_MAGIC) {
        stl_le_p(stub + RASPI5B_ARMSTUB_MAGIC_OFFSET, 0);
        stl_le_p(stub + RASPI5B_ARMSTUB_DTB_OFFSET, dtb);
        stl_le_p(stub + RASPI5B_ARMSTUB_KERNEL_OFFSET, kernel);
    }
    rom_add_blob_fixed_as(filename, stub, size, BCM2712_RAM_BASE, as);

    /* No PSCI here: the cores run from their reset vector, address 0 */
    for (unsigned int i = 0; i < machine->smp.cpus; i++) {
        qemu_register_reset(raspi5b_cpu_reset, &s->soc.cpu[i]);
    }
}

/*
 * Without -bios or secure=on, the firmware's own armstub: the kernel,
 * initrd and device tree go where the firmware puts them, as with -bios,
 * and the first core starts at address 0 in EL2 (EL1 with hvf), the level
 * BL31 enters the OS at, in a stub that passes the device tree in x0, as
 * BL31 does, and branches to the kernel. QEMU's PSCI over SMC stands in for
 * BL31's: the other cores wait, powered off, for CPU_ON.
 */
static void raspi5b_boot_builtin_armstub(Raspi5bMachineState *s,
                                         MachineState *machine)
{
    AddressSpace *as = arm_boot_address_space(&s->soc.cpu[0], &s->binfo);
    uint8_t stub[RASPI5B_BUILTIN_STUB_SIZE];
    hwaddr kernel, dtb;

    /* Before the tree is loaded, whose /psci node follows the conduit */
    for (unsigned int i = 0; i < machine->smp.cpus; i++) {
        Object *cpu = OBJECT(&s->soc.cpu[i]);

        object_property_set_int(cpu, "psci-conduit", QEMU_PSCI_CONDUIT_SMC,
                                &error_abort);
        object_property_set_bool(cpu, "start-powered-off", i != 0,
                                 &error_abort);
        qemu_register_reset(raspi5b_cpu_reset, &s->soc.cpu[i]);
    }
    kernel = raspi5b_load_as_firmware(s, machine,
                                      BCM2712_RAM_BASE + sizeof(stub), &dtb);

    for (unsigned int i = 0; i < ARRAY_SIZE(raspi5b_builtin_stub); i++) {
        stl_le_p(stub + 4 * i, raspi5b_builtin_stub[i]);
    }
    stq_le_p(stub + RASPI5B_BUILTIN_STUB_DTB, dtb);
    stq_le_p(stub + RASPI5B_BUILTIN_STUB_KERNEL, kernel);
    rom_add_blob_fixed_as("raspi5b.armstub", stub, sizeof(stub),
                          BCM2712_RAM_BASE, as);
}

static void raspi5b_pwr_button_release(void *opaque)
{
    Raspi5bMachineState *s = opaque;

    qemu_set_irq(s->pwr_button, 1);
}

/*
 * A reset leaves a press in progress alone, as it would a finger on the
 * button: the line stays low through it and comes back up on time
 */
static void raspi5b_powerdown_req(Notifier *n, void *opaque)
{
    Raspi5bMachineState *s = container_of(n, Raspi5bMachineState, powerdown);

    qemu_set_irq(s->pwr_button, 0);
    timer_mod(s->pwr_button_release,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              RASPI5B_PWR_BUTTON_PRESS_MS * SCALE_MS);
}

/*
 * Connect the power button, the LEDs and the SD card slot's card detect
 * switch to their GPIO lines, the power LED's on RP1. Hold the button and
 * the activity LED at the level of their pull-ups: released, dark. SDIO1
 * drives the switch's line from its reset on, low while a card is in the
 * slot.
 */
static void raspi5b_wire_gpio(Raspi5bMachineState *s)
{
    DeviceState *gio = DEVICE(&s->soc.gio);
    DeviceState *gio_aon = DEVICE(&s->soc.gio_aon);
    LEDState *act_led, *pwr_led;

    s->pwr_button = qdev_get_gpio_in(gio, RASPI5B_GIO_PWR_BUTTON);
    qemu_set_irq(s->pwr_button, 1);
    s->pwr_button_release = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                         raspi5b_pwr_button_release, s);
    s->powerdown.notify = raspi5b_powerdown_req;
    qemu_register_powerdown_notifier(&s->powerdown);

    act_led = led_create_simple(OBJECT(s), GPIO_POLARITY_ACTIVE_LOW,
                                LED_COLOR_GREEN, "ACT");
    qdev_connect_gpio_out(gio_aon, RASPI5B_AON_GPIO_ACT_LED,
                          qdev_get_gpio_in(DEVICE(act_led), 0));
    qemu_set_irq(qdev_get_gpio_in(gio_aon, RASPI5B_AON_GPIO_ACT_LED), 1);
    pwr_led = led_create_simple(OBJECT(s), GPIO_POLARITY_ACTIVE_LOW,
                                LED_COLOR_RED, "PWR");
    qdev_connect_gpio_out(DEVICE(&s->rp1.gpio), RASPI5B_RP1_GPIO_PWR_LED,
                          qdev_get_gpio_in(DEVICE(pwr_led), 0));

    qemu_set_irq(qdev_get_gpio_in(gio_aon, RASPI5B_AON_GPIO_SD_VCC), 1);
    qdev_connect_gpio_out_named(DEVICE(&s->soc.sdio[0]), "card-inserted", 0,
        qemu_irq_invert(qdev_get_gpio_in(gio_aon,
                                          RASPI5B_AON_GPIO_SD_CDET_N)));
}

/*
 * The card in the SD card slot, from -drive if=sd. Without one, QEMU's
 * default drive stands in, a slot without a card until the monitor's
 * "change sd0" inserts one; with -nodefaults, the slot stays empty. The
 * lines that switch the slot's supply and its signals to 1.8 V go to the
 * card, which heeds them if it has "uhs-i" set.
 */
static void raspi5b_sd_card(Raspi5bMachineState *s)
{
    DriveInfo *di = drive_get(IF_SD, 0, 0);
    BusState *bus = qdev_get_child_bus(DEVICE(&s->soc), "sd-bus");
    DeviceState *gio_aon = DEVICE(&s->soc.gio_aon);
    DeviceState *card;

    if (!di) {
        return;
    }
    card = qdev_new(TYPE_SD_CARD);
    /* For the monitor: the card is /machine/sd-card */
    object_property_add_child(OBJECT(s), "sd-card", OBJECT(card));
    qdev_prop_set_drive_err(card, "drive", blk_by_legacy_dinfo(di),
                            &error_fatal);
    qdev_realize_and_unref(card, bus, &error_fatal);
    qdev_connect_gpio_out(gio_aon, RASPI5B_AON_GPIO_SD_VCC,
                          qdev_get_gpio_in_named(card, "supply", 0));
    qdev_connect_gpio_out(gio_aon, RASPI5B_AON_GPIO_SD_IO_1V8,
                          qdev_get_gpio_in_named(card, "signal-1v8", 0));
}

/*
 * What a reset leaves for the boot it starts (the reset status, the
 * firmware's reboot flags and the boot count) may be given for the first
 * boot, as the properties of those names read it from a machine whose
 * guest has asked for a reset that QEMU has not made yet: the first boot
 * is then the one that reset would have started, for a host that runs
 * QEMU afresh for each boot.
 */
static void raspi5b_carry_reset(Raspi5bMachineState *s)
{
    if (s->reset_status_set) {
        s->soc.pm.rsts = s->reset_status;
    }
    s->soc.property.reboot_flags = s->reboot_flags;
}

/* A PHY that is a device: beside the MAC, and with its reset and interrupt */
static void raspi5b_add_phy(Raspi5bMachineState *s)
{
    DeviceState *gem = DEVICE(&s->rp1.gem);
    DeviceState *gpio = DEVICE(&s->rp1.gpio);
    DeviceState *phy;

    object_initialize_child(OBJECT(s), "phy", &s->phy, TYPE_BCM54210PE);
    phy = DEVICE(&s->phy);
    qdev_realize(phy, NULL, &error_fatal);
    qdev_prop_set_uint8(gem, "phy-addr", s->board->phy_addr);
    qdev_prop_set_uint32(gem, "pclk-hz", RASPI_CM5_GEM_PCLK_HZ);
    object_property_set_link(OBJECT(gem), "phy", OBJECT(phy), &error_abort);
    qdev_connect_gpio_out(gpio, RASPI5B_RP1_GPIO_PHY_RESET,
                          qdev_get_gpio_in_named(phy, "reset", 0));
    qdev_connect_gpio_out_named(phy, "int", 0,
                                qdev_get_gpio_in(gpio,
                                                 RASPI_CM5_RP1_GPIO_PHY_INT));
}

static void raspi5b_machine_init(MachineState *machine)
{
    Raspi5bMachineState *s = RASPI5B_MACHINE(machine);
    DeviceState *soc;

    if (!is_power_of_2(machine->ram_size) ||
        machine->ram_size < BCM2712_RAM_SIZE_MIN ||
        machine->ram_size > BCM2712_RAM_SIZE_MAX) {
        error_report("Raspberry Pi 5 boards have 1, 2, 4, 8 or 16 GiB of RAM");
        exit(EXIT_FAILURE);
    }
    if ((hvf_enabled() || kvm_enabled()) && s->secure) {
        error_report("hardware acceleration cannot run a guest at EL3");
        exit(EXIT_FAILURE);
    }
    if (machine->firmware && !s->secure) {
        error_report("-bios loads firmware that runs at EL3; "
                     "use -M raspi5b,secure=on");
        exit(EXIT_FAILURE);
    }
    if ((s->dtb_addr_set || s->dtb_end_set || s->kernel_addr_set) &&
        s->secure && !machine->firmware) {
        error_report("dtb-address, dtb-end and kernel-address place what "
                     "the firmware loads, which secure=on without -bios "
                     "does not model");
        exit(EXIT_FAILURE);
    }
    if (s->dtb_addr_set &&
        (s->dtb_addr % 8 || s->dtb_addr >= BCM2712_VC_RAM_BASE)) {
        error_report("dtb-address must be a multiple of 8 below 0x%x",
                     BCM2712_VC_RAM_BASE);
        exit(EXIT_FAILURE);
    }
    if (s->dtb_end_set && s->dtb_end > BCM2712_VC_RAM_BASE) {
        error_report("dtb-end must be at most 0x%x", BCM2712_VC_RAM_BASE);
        exit(EXIT_FAILURE);
    }
    if (s->kernel_addr_set &&
        (s->kernel_addr % 4 || s->kernel_addr >= BCM2712_VC_RAM_BASE)) {
        error_report("kernel-address must be a multiple of 4 below 0x%x",
                     BCM2712_VC_RAM_BASE);
        exit(EXIT_FAILURE);
    }
    s->board_rev = raspi5b_board_rev(machine->ram_size, s->stepping,
                                     s->board->rev_type);

    memory_region_add_subregion(get_system_memory(), BCM2712_RAM_BASE,
                                machine->ram);

    object_initialize_child(OBJECT(machine), "soc", &s->soc, TYPE_BCM2712);
    soc = DEVICE(&s->soc);
    qdev_prop_set_uint32(soc, "num-cpus", machine->smp.cpus);
    qdev_prop_set_string(soc, "cpu-type", machine->cpu_type);
    qdev_prop_set_bit(soc, "has-el3", s->secure);
    qdev_prop_set_uint8(soc, "stepping", s->stepping);
    qdev_prop_set_bit(soc, "pcie2-preinit", s->pcie2_preinit);
    object_property_set_link(OBJECT(soc), "ram", OBJECT(machine->ram),
                             &error_abort);
    qdev_prop_set_uint32(soc, "board-rev", s->board_rev);
    qdev_prop_set_uint64(soc, "board-serial", s->serial);
    /* The command line tag answers with -append: cmdline.txt's part */
    qdev_prop_set_string(soc, "command-line", machine->kernel_cmdline);
    /* The RP1, PCIe2's only device, whose MAC has the board's address */
    object_initialize_child(OBJECT(machine), "rp1", &s->rp1, TYPE_RP1);
    qemu_configure_nic_device(DEVICE(&s->rp1.gem), true, NULL);
    qemu_macaddr_default_if_unset(&s->rp1.gem.conf.macaddr);
    s->soc.property.parent_obj.macaddr = s->rp1.gem.conf.macaddr;
    qdev_realize(soc, NULL, &error_fatal);
    raspi5b_carry_reset(s);
    raspi5b_sd_card(s);
    for (int i = 0; i < RP1_NUM_UARTS; i++) {
        qdev_prop_set_chr(DEVICE(&s->rp1.uart[i]), "chardev",
                          serial_hd(RASPI5B_RP1_UART_SERIAL + i));
    }
    for (int i = 0; machine->audiodev && i < RP1_NUM_I2S; i++) {
        qdev_prop_set_string(DEVICE(&s->rp1.i2s[i]), "audiodev",
                             machine->audiodev);
    }
    if (s->board->ptp_phy) {
        raspi5b_add_phy(s);
    }
    qdev_realize(DEVICE(&s->rp1),
                 BUS(pci_bridge_get_sec_bus(PCI_BRIDGE(&s->soc.pcie[2].root))),
                 &error_fatal);
    raspi5b_wire_gpio(s);
    /* A monitor on HDMI0 */
    i2c_slave_create_simple(s->soc.ddc[0].bus, TYPE_I2CDDC,
                            RASPI5B_DDC_EDID_ADDR);

    s->binfo = (struct arm_boot_info) {
        .ram_size = machine->ram_size,
        .loader_start = BCM2712_RAM_BASE,
        /* Disabled by arm_load_kernel() if the guest itself starts in EL3 */
        .psci_conduit = QEMU_PSCI_CONDUIT_SMC,
        .modify_dtb = raspi5b_modify_dtb,
        .get_dtb = s->builtin_dtb ? raspi5b_get_dtb : NULL,
    };
    if (machine->firmware) {
        s->binfo.dtb_filename = machine->dtb;
        raspi5b_boot_armstub(s, machine);
    } else if (!s->secure) {
        s->binfo.dtb_filename = machine->dtb;
        raspi5b_boot_builtin_armstub(s, machine);
    } else {
        arm_load_kernel(&s->soc.cpu[0], machine, &s->binfo);
    }
    qemu_register_reset_nosnapshotload(raspi5b_bootloader, s);
    vmstate_register(NULL, 0, &vmstate_raspi5b, s);
    s->speed_ratio = hvf_enabled() && !s->host_speed ?
                     raspi5b_speed_start(s->speed_ratio) : 0;
}

static char *raspi5b_get_stepping(Object *obj, Error **errp)
{
    return g_strdup(raspi5b_steppings[RASPI5B_MACHINE(obj)->stepping]);
}

static void raspi5b_set_stepping(Object *obj, const char *value, Error **errp)
{
    for (int i = 0; i < ARRAY_SIZE(raspi5b_steppings); i++) {
        if (!strcmp(value, raspi5b_steppings[i])) {
            RASPI5B_MACHINE(obj)->stepping = i;
            return;
        }
    }
    error_setg(errp, "soc-stepping must be c1 or d0, not '%s'", value);
}

/*
 * For the options that only have an effect before the machine exists, such
 * as the state a reset leaves, which reads as it stands afterwards
 */
static bool raspi5b_settable(const char *name, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "'%s' can only be set when the machine is created",
                   name);
        return false;
    }
    return true;
}

static char *raspi5b_get_cpu_speed(Object *obj, Error **errp)
{
    return g_strdup(RASPI5B_MACHINE(obj)->host_speed ? "host" : "pi5");
}

static void raspi5b_set_cpu_speed(Object *obj, const char *value, Error **errp)
{
    if (!raspi5b_settable("cpu-speed", errp)) {
        return;
    }
    if (strcmp(value, "pi5") && strcmp(value, "host")) {
        error_setg(errp, "cpu-speed must be pi5 or host, not '%s'", value);
        return;
    }
    RASPI5B_MACHINE(obj)->host_speed = !strcmp(value, "host");
}

static void raspi5b_get_speed_ratio(Object *obj, Visitor *v, const char *name,
                                    void *opaque, Error **errp)
{
    visit_type_number(v, name, &RASPI5B_MACHINE(obj)->speed_ratio, errp);
}

static void raspi5b_set_speed_ratio(Object *obj, Visitor *v, const char *name,
                                    void *opaque, Error **errp)
{
    double value;

    if (!raspi5b_settable(name, errp) ||
        !visit_type_number(v, name, &value, errp)) {
        return;
    }
    if (!(value >= 1 && value <= RASPI5B_SPEED_RATIO_MAX)) {
        error_setg(errp, "%s must be from 1 to %d", name,
                   RASPI5B_SPEED_RATIO_MAX);
        return;
    }
    RASPI5B_MACHINE(obj)->speed_ratio = value;
}

static bool raspi5b_get_secure(Object *obj, Error **errp)
{
    return RASPI5B_MACHINE(obj)->secure;
}

static void raspi5b_set_secure(Object *obj, bool value, Error **errp)
{
    RASPI5B_MACHINE(obj)->secure = value;
}

static void raspi5b_get_serial(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    visit_type_uint64(v, name, &RASPI5B_MACHINE(obj)->serial, errp);
}

static void raspi5b_set_serial(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    visit_type_uint64(v, name, &RASPI5B_MACHINE(obj)->serial, errp);
}

static void raspi5b_get_dtb_addr(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    visit_type_uint64(v, name, &RASPI5B_MACHINE(obj)->dtb_addr, errp);
}

static void raspi5b_set_dtb_addr(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    Raspi5bMachineState *s = RASPI5B_MACHINE(obj);

    if (visit_type_uint64(v, name, &s->dtb_addr, errp)) {
        s->dtb_addr_set = true;
    }
}

static void raspi5b_get_dtb_end(Object *obj, Visitor *v, const char *name,
                                void *opaque, Error **errp)
{
    visit_type_uint64(v, name, &RASPI5B_MACHINE(obj)->dtb_end, errp);
}

static void raspi5b_set_dtb_end(Object *obj, Visitor *v, const char *name,
                                void *opaque, Error **errp)
{
    Raspi5bMachineState *s = RASPI5B_MACHINE(obj);

    if (visit_type_uint64(v, name, &s->dtb_end, errp)) {
        s->dtb_end_set = true;
    }
}

static void raspi5b_get_kernel_addr(Object *obj, Visitor *v,
                                    const char *name, void *opaque,
                                    Error **errp)
{
    visit_type_uint64(v, name, &RASPI5B_MACHINE(obj)->kernel_addr, errp);
}

static void raspi5b_set_kernel_addr(Object *obj, Visitor *v,
                                    const char *name, void *opaque,
                                    Error **errp)
{
    Raspi5bMachineState *s = RASPI5B_MACHINE(obj);

    if (visit_type_uint64(v, name, &s->kernel_addr, errp)) {
        s->kernel_addr_set = true;
    }
}

static bool raspi5b_get_pcie2_preinit(Object *obj, Error **errp)
{
    return RASPI5B_MACHINE(obj)->pcie2_preinit;
}

static void raspi5b_set_pcie2_preinit(Object *obj, bool value, Error **errp)
{
    RASPI5B_MACHINE(obj)->pcie2_preinit = value;
}

static bool raspi5b_get_builtin_dtb(Object *obj, Error **errp)
{
    return RASPI5B_MACHINE(obj)->builtin_dtb;
}

static void raspi5b_set_builtin_dtb(Object *obj, bool value, Error **errp)
{
    RASPI5B_MACHINE(obj)->builtin_dtb = value;
}

static void raspi5b_get_reset_status(Object *obj, Visitor *v,
                                     const char *name, void *opaque,
                                     Error **errp)
{
    Raspi5bMachineState *s = RASPI5B_MACHINE(obj);
    uint32_t value = phase_check(PHASE_MACHINE_INITIALIZED) ?
                     s->soc.pm.rsts : s->reset_status;

    visit_type_uint32(v, name, &value, errp);
}

static void raspi5b_set_reset_status(Object *obj, Visitor *v,
                                     const char *name, void *opaque,
                                     Error **errp)
{
    Raspi5bMachineState *s = RASPI5B_MACHINE(obj);

    if (raspi5b_settable(name, errp) &&
        visit_type_uint32(v, name, &s->reset_status, errp)) {
        s->reset_status_set = true;
    }
}

static void raspi5b_get_reboot_flags(Object *obj, Visitor *v,
                                     const char *name, void *opaque,
                                     Error **errp)
{
    Raspi5bMachineState *s = RASPI5B_MACHINE(obj);
    uint32_t value = phase_check(PHASE_MACHINE_INITIALIZED) ?
                     s->soc.property.reboot_flags : s->reboot_flags;

    visit_type_uint32(v, name, &value, errp);
}

static void raspi5b_set_reboot_flags(Object *obj, Visitor *v,
                                     const char *name, void *opaque,
                                     Error **errp)
{
    Raspi5bMachineState *s = RASPI5B_MACHINE(obj);

    if (raspi5b_settable(name, errp)) {
        visit_type_uint32(v, name, &s->reboot_flags, errp);
    }
}

static void raspi5b_get_boot_count(Object *obj, Visitor *v,
                                   const char *name, void *opaque,
                                   Error **errp)
{
    visit_type_uint8(v, name, &RASPI5B_MACHINE(obj)->boot_count, errp);
}

static void raspi5b_set_boot_count(Object *obj, Visitor *v,
                                   const char *name, void *opaque,
                                   Error **errp)
{
    Raspi5bMachineState *s = RASPI5B_MACHINE(obj);

    if (raspi5b_settable(name, errp)) {
        visit_type_uint8(v, name, &s->boot_count, errp);
    }
}

static void raspi5b_get_boot_partition(Object *obj, Visitor *v,
                                       const char *name, void *opaque,
                                       Error **errp)
{
    visit_type_uint32(v, name, &RASPI5B_MACHINE(obj)->boot_partition, errp);
}

static void raspi5b_set_boot_partition(Object *obj, Visitor *v,
                                       const char *name, void *opaque,
                                       Error **errp)
{
    Raspi5bMachineState *s = RASPI5B_MACHINE(obj);

    if (raspi5b_settable(name, errp) &&
        visit_type_uint32(v, name, &s->boot_partition, errp)) {
        s->boot_partition_set = true;
    }
}

static void raspi5b_machine_instance_init(Object *obj)
{
    Raspi5bMachineState *s = RASPI5B_MACHINE(obj);

    s->board = &raspi5b_board;
    s->serial = RASPI5B_DEFAULT_SERIAL;
    s->builtin_dtb = true;
}

static void raspi_cm5_machine_instance_init(Object *obj)
{
    RASPI5B_MACHINE(obj)->board = &raspi_cm5_board;
}

static void raspi_cm5_machine_class_init(ObjectClass *oc, const void *data)
{
    MACHINE_CLASS(oc)->desc =
        "Raspberry Pi Compute Module 5 Lite on its IO Board (BCM2712)";
}

/*
 * For hvf, whose default of 36 bits ends below the BCM2712's peripherals:
 * the PCIe2 window, the map's last, ends at 128 GiB
 */
static int raspi5b_get_physical_address_range(MachineState *ms,
                                              int default_ipa_size,
                                              int max_ipa_size)
{
    const int needed = 37;

    if (max_ipa_size < needed) {
        error_report("raspi5b needs %d bits of physical address, and the "
                     "host's hypervisor has %d", needed, max_ipa_size);
        return -1;
    }
    /* Both sizes are ones that ID_AA64MMFR0_EL1.PARange can hold */
    return default_ipa_size >= needed ? default_ipa_size : max_ipa_size;
}

/*
 * Hypervisor.framework runs the host's own cores, without EL3, and with
 * their counter's frequency in place of 54 MHz. They have no EL2 either: the
 * framework does not report the moves between EL2 and EL1 that a GICv2
 * outside the kernel has to follow, so the guest starts in EL1.
 */
static const char *raspi5b_get_default_cpu_type(const MachineState *ms)
{
    return hvf_enabled() || kvm_enabled() ? ARM_CPU_TYPE_NAME("host")
                                          : ARM_CPU_TYPE_NAME("cortex-a76");
}

static GPtrArray *raspi5b_get_valid_cpu_types(const MachineState *ms)
{
    GPtrArray *types = g_ptr_array_new_with_free_func(g_free);

    g_ptr_array_add(types, g_strdup(raspi5b_get_default_cpu_type(ms)));
    return types;
}

static void raspi5b_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Raspberry Pi 5 Model B (BCM2712)";
    mc->init = raspi5b_machine_init;
    mc->get_physical_address_range = raspi5b_get_physical_address_range;
    mc->get_default_cpu_type = raspi5b_get_default_cpu_type;
    mc->get_valid_cpu_types = raspi5b_get_valid_cpu_types;
    mc->min_cpus = 1;
    mc->max_cpus = BCM2712_NUM_CPUS;
    mc->default_cpus = BCM2712_NUM_CPUS;
    mc->default_ram_size = 2 * GiB;
    mc->default_ram_id = "ram";
    mc->no_parallel = 1;
    mc->no_floppy = 1;
    mc->no_cdrom = 1;
    /* -drive goes in the SD card slot, which is empty by default */
    mc->block_default_type = IF_SD;
    mc->auto_create_sdcard = true;
    /* PCI address 0 is decoded: RP1's peripherals are there on PCIe2 */
    mc->pci_allow_0_address = true;
    /* What the RP1's I2S controllers play and record */
    machine_add_audiodev_property(mc);

    object_class_property_add_bool(oc, "secure", raspi5b_get_secure,
                                   raspi5b_set_secure);
    object_class_property_set_description(oc, "secure",
        "Expose EL3 and the GIC Security Extensions to the guest. "
        "When off (the default), QEMU provides PSCI in place of the "
        "firmware's TF-A BL31, which -bios loads when on. A Linux "
        "Image given with -kernel starts at EL2 either way with TCG; "
        "EL3 needs -bios or an ELF -kernel. Not available with hvf, which "
        "starts the guest at EL1");

    object_class_property_add_str(oc, "cpu-speed", raspi5b_get_cpu_speed,
                                  raspi5b_set_cpu_speed);
    object_class_property_set_description(oc, "cpu-speed",
        "With hvf, the speed of the guest's cores: pi5 (the default) times "
        "the host's at start-up and holds them to about a Raspberry Pi 5's, "
        "host lets them run at full speed. TCG always runs as fast as it can");

    object_class_property_add(oc, "cpu-speed-ratio", "number", NULL,
                              raspi5b_get_speed_ratio,
                              raspi5b_set_speed_ratio, NULL, NULL);
    object_class_property_set_description(oc, "cpu-speed-ratio",
        "With hvf and cpu-speed=pi5, how many times as fast as a Raspberry "
        "Pi 5's the host's cores are, from 1 to "
        stringify(RASPI5B_SPEED_RATIO_MAX) ", instead of timing them; "
        "a running machine reads the one in use, 0 if it holds none");

    object_class_property_add_str(oc, "soc-stepping", raspi5b_get_stepping,
                                  raspi5b_set_stepping);
    object_class_property_set_description(oc, "soc-stepping",
        "The BCM2712's stepping: c1 (the default), of the first boards, or "
        "d0, of later ones, which are board revision 1.1. A -dtb must be "
        "for the same one: the firmware's bcm2712-rpi-5-b.dtb is for a C1, "
        "its bcm2712d0-rpi-5-b.dtb for a D0");

    object_class_property_add_bool(oc, "builtin-dtb",
                                   raspi5b_get_builtin_dtb,
                                   raspi5b_set_builtin_dtb);
    object_class_property_set_description(oc, "builtin-dtb",
        "Without -dtb, give the guest a device tree generated from the "
        "model (the default); when off, give it none, like an empty "
        "device_tree= line in the firmware's config.txt");

    object_class_property_add_bool(oc, "pcie2-preinit",
                                   raspi5b_get_pcie2_preinit,
                                   raspi5b_set_pcie2_preinit);
    object_class_property_set_description(oc, "pcie2-preinit",
        "Start PCIe2, RP1's link, as the firmware leaves it with "
        "pciex4_reset=0 in config.txt: PERST# released, CPU "
        "0x1f_0000_0000 mapped to PCI 0 and RAM at PCI 0x10_0000_0000. "
        "When off (the default, as the firmware resets it), PCIe2 starts "
        "in reset");

    object_class_property_add(oc, "dtb-address", "uint64", &uint64_type_info,
                              raspi5b_get_dtb_addr, raspi5b_set_dtb_addr, NULL,
                              NULL);
    object_class_property_set_description(oc, "dtb-address",
        "Where the firmware places the device tree, like "
        "device_tree_address= in its config.txt; by default, above the "
        "kernel and initrd");

    object_class_property_add(oc, "dtb-end", "uint64", &uint64_type_info,
                              raspi5b_get_dtb_end, raspi5b_set_dtb_end, NULL,
                              NULL);
    object_class_property_set_description(oc, "dtb-end",
        "Where the device tree the firmware writes must end by, like "
        "device_tree_end= in its config.txt; a larger tree stops the boot");

    object_class_property_add(oc, "kernel-address", "uint64", &uint64_type_info,
                              raspi5b_get_kernel_addr, raspi5b_set_kernel_addr,
                              NULL, NULL);
    object_class_property_set_description(oc, "kernel-address",
        "Where the firmware loads a kernel that is not an ELF, like "
        "kernel_address= in its config.txt; by default 0x200000 plus an "
        "arm64 Image's text_offset");

    object_class_property_add(oc, "serial", "uint64", &uint64_type_info,
                              raspi5b_get_serial, raspi5b_set_serial, NULL,
                              NULL);
    object_class_property_set_description(oc, "serial",
        "The board serial number the firmware reports (GET_BOARD_SERIAL)");

    object_class_property_add(oc, "boot-partition", "uint32", &uint32_type_info,
                              raspi5b_get_boot_partition,
                              raspi5b_set_boot_partition, NULL, NULL);
    object_class_property_set_description(oc, "boot-partition",
        "The partition of the SD card the boot files come from, which the "
        "firmware reports; by default, the one the reset status asks for");

    object_class_property_add(oc, "reset-status", "uint32", &uint32_type_info,
                              raspi5b_get_reset_status,
                              raspi5b_set_reset_status, NULL, NULL);
    object_class_property_set_description(oc, "reset-status",
        "PM_RSTS for the first boot, with the partition the OS asked for "
        "(by default, a power-on's); a running machine reads it as it is");

    object_class_property_add(oc, "reboot-flags", "uint32", &uint32_type_info,
                              raspi5b_get_reboot_flags,
                              raspi5b_set_reboot_flags, NULL, NULL);
    object_class_property_set_description(oc, "reboot-flags",
        "The firmware's reboot flags for the first boot (1: tryboot); a "
        "running machine reads those the OS has set for the next");

    object_class_property_add(oc, "boot-count", "uint8", &uint8_type_info,
                              raspi5b_get_boot_count, raspi5b_set_boot_count,
                              NULL, NULL);
    object_class_property_set_description(oc, "boot-count",
        "The boots before the first one, as the firmware counts them in 8 "
        "bits; a running machine reads its boots so far");
}

static const TypeInfo raspi5b_machine_types[] = {
    {
        .name           = TYPE_RASPI5B_MACHINE,
        .parent         = TYPE_MACHINE,
        .instance_size  = sizeof(Raspi5bMachineState),
        .class_init     = raspi5b_machine_class_init,
        .instance_init  = raspi5b_machine_instance_init,
        .is_available   = target_aarch64,
    },
    {
        .name           = TYPE_RASPI_CM5_MACHINE,
        .parent         = TYPE_RASPI5B_MACHINE,
        .class_init     = raspi_cm5_machine_class_init,
        .instance_init  = raspi_cm5_machine_instance_init,
        .is_available   = target_aarch64,
    },
};

DEFINE_TYPES(raspi5b_machine_types)
