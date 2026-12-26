/*
 * pcie: the /init with which the PCIe tests boot Raspberry Pi OS's kernel
 * from an NVMe drive.
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * It runs from the root file system on the drive. It loads the modules
 * of the Intel igb Ethernet driver that the drive holds in /lib/modules,
 * brings the controller's interface up and exchanges Ethernet frames with
 * the test on the other end of the link (net.h). It reports each step
 * through the kernel log, which reaches the console, and powers off.
 */

#define PROGRAM "pcie"
#include "net.h"

static const char *const modules[] = {
    "/lib/modules/i2c-algo-bit.ko",
    "/lib/modules/igb.ko",
};

static void load_module(const char *path)
{
    int fd = open_file(path, O_RDONLY);

    if (fd < 0 || syscall(SYS_finit_module, fd, "", 0, 0)) {
        fail(path);
    }
    syscall(SYS_close, fd, 0, 0, 0);
    say("loaded ", path);
}

void init_main(void)
{
    open_log();
    say("running from the root file system", "");
    for (unsigned m = 0; m < sizeof(modules) / sizeof(modules[0]); m++) {
        load_module(modules[m]);
    }
    net_ping("igb");
    say("powering off", "");
    power(REBOOT_POWER_OFF);
}
