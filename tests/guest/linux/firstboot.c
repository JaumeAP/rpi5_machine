/*
 * firstboot: the /init with which the rpi5-boot tests boot Raspberry Pi
 * OS's kernel, from an initramfs.
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * On a boot whose command line has Raspberry Pi OS's first-boot init=, it
 * does to the SD card what that first boot does before it reboots: it
 * gives the card a new disk identifier, which renames every partition's
 * PARTUUID, rewrites cmdline.txt in the boot partition to match, without
 * the init=, and reboots. The boot that follows, from the new command
 * line, powers off. Each boot reports its command line and the card's
 * disk identifier through the kernel log, which reaches every console
 * (Raspberry Pi OS's cmdline.txt makes tty1 /dev/console).
 */

#define PROGRAM "firstboot"
#include "init.h"

/* What cmdline.txt has until Raspberry Pi OS's first boot is over */
#define FIRSTBOOT           " init=/usr/lib/raspberrypi-sys-mods/firstboot"

/* The MBR's disk identifier, and the one this program gives the card */
#define DISK_ID_OFFSET      440
#define NEW_DISK_ID         0x5eed2712u

#define CARD                "/dev/mmcblk0"
#define BOOT_PARTITION      "/dev/mmcblk0p1"

/* How long the card has to appear, in 10 ms steps */
#define CARD_WAIT           2000

static void wait_for(const char *path)
{
    for (int i = 0; i < CARD_WAIT; i++) {
        int fd = open_file(path, O_RDONLY);

        if (fd >= 0) {
            syscall(SYS_close, fd, 0, 0, 0);
            return;
        }
        sleep_ms(10);
    }
    fail(path);
}

/*
 * @text with Raspberry Pi OS's first-boot init= removed and the disk
 * identifier @from, as PARTUUIDs spell it, turned into @to
 */
static void rewrite(char *out, u64 size, const char *text, const char *from,
                    const char *to)
{
    u64 n = 0;

    while (*text && n < size - 9) {
        if (starts_with(text, FIRSTBOOT)) {
            text += length(FIRSTBOOT);
        } else if (starts_with(text, from)) {
            memcpy(out + n, to, 8);
            n += 8;
            text += 8;
        } else {
            out[n++] = *text++;
        }
    }
    out[n] = 0;
}

static char cmdline[4096], text[4096], rewritten[4096];

void init_main(void)
{
    char id[9], new_id[9];
    u8 raw[4];
    u32 disk_id;
    int card;
    u64 n;

    open_log();
    mount("proc", "/proc", "proc");

    read_file("/proc/cmdline", cmdline, sizeof(cmdline));
    n = length(cmdline);
    if (n && cmdline[n - 1] == '\n') {
        cmdline[n - 1] = 0;
    }
    say("command line: ", cmdline);

    wait_for(BOOT_PARTITION);
    card = open_file(CARD, O_RDWR);
    if (card < 0 ||
        syscall(SYS_pread64, card, raw, 4, DISK_ID_OFFSET) != 4) {
        fail(CARD);
    }
    disk_id = raw[0] | raw[1] << 8 | raw[2] << 16 | (u32)raw[3] << 24;
    hex32(id, disk_id);
    say("disk identifier ", id);

    if (!find(cmdline, FIRSTBOOT)) {
        say("powering off", "");
        power(REBOOT_POWER_OFF);
    }

    mount(BOOT_PARTITION, "/boot", "vfat");
    read_file("/boot/cmdline.txt", text, sizeof(text));
    hex32(new_id, NEW_DISK_ID);
    rewrite(rewritten, sizeof(rewritten), text, id, new_id);
    write_file("/boot/cmdline.txt", rewritten);
    if (syscall(SYS_umount2, "/boot", 0, 0, 0)) {
        fail("/boot");
    }

    raw[0] = NEW_DISK_ID & 0xff;
    raw[1] = NEW_DISK_ID >> 8 & 0xff;
    raw[2] = NEW_DISK_ID >> 16 & 0xff;
    raw[3] = NEW_DISK_ID >> 24;
    if (syscall(SYS_pwrite64, card, raw, 4, DISK_ID_OFFSET) != 4 ||
        syscall(SYS_fsync, card, 0, 0, 0)) {
        fail(CARD);
    }
    say("new disk identifier ", new_id);
    say("rebooting", "");
    power(REBOOT_RESTART);
}
