#!/usr/bin/env python3
#
# Functional tests that boot Raspberry Pi OS's kernel and UEFI firmware on
# the Raspberry Pi 5 machine and use its devices from a shell
#
# Copyright (c) 2026 A7om
#
# SPDX-License-Identifier: GPL-2.0-or-later

import os

from qemu_test import Asset, LinuxKernelTest
from qemu_test import exec_command_and_wait_for_pattern
from qemu_test import wait_for_console_pattern


class Aarch64Raspi5Machine(LinuxKernelTest):

    # A release of the Raspberry Pi firmware: the 64-bit kernel with 4 KiB
    # pages (kernel_2712.img has 16 KiB ones, which the programs below
    # aren't linked for), and the device tree that the Pi 5's boot loader
    # starts from
    FIRMWARE_URL = ('https://raw.githubusercontent.com/raspberrypi/firmware/'
                    '1.20260915/boot/')
    ASSET_KERNEL = Asset(
        FIRMWARE_URL + 'kernel8.img',
        'f80aa8bb092c0df9401065ec1b4ee8b8846c4d9a1bb3272662b50acbd89da68b')
    ASSET_DTB = Asset(
        FIRMWARE_URL + 'bcm2712-rpi-5-b.dtb',
        'a5165cb562035f479ea9f5a81cedf7b6596ea32a0598608c4dc3b77ada909c60')

    # The same BusyBox system as an initramfs and as a file system
    ROOTFS_URL = ('https://raw.githubusercontent.com/groeck/linux-build-test/'
                  '86b2be1384d41c8c388e63078a847f1e1c4cb1de/rootfs/arm64/')
    ASSET_INITRD = Asset(
        ROOTFS_URL + 'rootfs.cpio.gz',
        '7c0b16d1853772f6f4c3ca63e789b3b9ff4936efac9c8a01fb0c98c05c7a7648')
    ASSET_ROOTFS = Asset(
        ROOTFS_URL + 'rootfs.ext2.gz',
        'ca6cf04705d4c11527a27ce5dc4edbdb959f961130db58dd8c1f8f07d8bcbe4a')

    # TF-A and EDK2 in one image, which the boot loader would start at EL3,
    # with the device tree it expects
    ASSET_EDK2 = Asset(
        ('https://github.com/worproject/rpi5-uefi/releases/download/v0.3/'
         'RPi5_UEFI_Release_v0.3.zip'),
        '2337df318845448ebcc8a6a587d15dccec44b54c665ece21250d2f6170732724')

    # QEMU's SD cards are a power of two in size
    CARD_SIZE = 64 << 20

    def launch(self, command_line, *args, dtb=True):
        """Boot the kernel to a shell, with the firmware's device tree or
        the machine's own"""
        self.set_machine('raspi5b')
        self.vm.set_console()
        self.vm.add_args('-kernel', self.ASSET_KERNEL.fetch(),
                         '-append', (self.KERNEL_COMMON_COMMAND_LINE +
                                     'console=ttyAMA10,115200 panic=-1 ' +
                                     'noreboot ' +
                                     command_line),
                         '-no-reboot', *args)
        if dtb:
            self.vm.add_args('-dtb', self.ASSET_DTB.fetch())
        self.vm.launch()
        self.wait_for_console_pattern(
            'Machine model: Raspberry Pi 5 Model B Rev 1.0')
        self.wait_for_console_pattern('smp: Brought up 1 node, 4 CPUs')
        self.wait_for_console_pattern('Boot successful.')

    def power_off(self):
        """Shut down, which ends QEMU"""
        exec_command_and_wait_for_pattern(self, 'poweroff',
                                          'reboot: Power down')
        self.vm.wait()
        self.assertEqual(self.vm.exitcode(), 0)

    def rootfs(self):
        """A drive's image that holds the root file system"""
        path = self.uncompress(self.ASSET_ROOTFS)
        os.truncate(path, self.CARD_SIZE)
        return path

    def test_initrd(self):
        self.launch('', '-initrd', self.ASSET_INITRD.fetch())
        exec_command_and_wait_for_pattern(
            self, 'echo cores: $(nproc)', 'cores: 4')
        exec_command_and_wait_for_pattern(
            self, 'cat /proc/device-tree/model',
            'Raspberry Pi 5 Model B Rev 1.0')
        exec_command_and_wait_for_pattern(
            self, 'cat /proc/iomem', '107d001000.serial')
        exec_command_and_wait_for_pattern(
            self, 'cat /proc/interrupts', 'GICv2')
        self.power_off()

    def test_sd_card(self):
        self.launch('root=/dev/mmcblk0 rootwait',
                    '-drive', f'if=sd,format=raw,file={self.rootfs()}')
        exec_command_and_wait_for_pattern(
            self, 'cat /proc/mounts', '/dev/root / ext')
        self.power_off()

    def test_nvme(self):
        """PCIe1, which the firmware's tree leaves disabled until a
        config.txt enables it, and the machine's own tree has enabled"""
        self.require_device('nvme')
        self.launch('root=/dev/nvme0n1 rootwait',
                    '-drive',
                    f'if=none,id=root,format=raw,file={self.rootfs()}',
                    '-device', 'nvme,drive=root,serial=raspi5b,bus=pcie1.0',
                    dtb=False)
        exec_command_and_wait_for_pattern(
            self, 'cat /proc/mounts', '/dev/root / ext')
        self.power_off()

    def test_ethernet(self):
        """The RP1's Ethernet controller, behind PCIe"""
        self.require_netdev('user')
        self.launch('', '-initrd', self.ASSET_INITRD.fetch(),
                    '-nic', 'user')
        # Up since the start, with an address from QEMU's DHCP server
        exec_command_and_wait_for_pattern(
            self, 'ip address show dev eth0', 'inet 10.0.2.15/24')
        exec_command_and_wait_for_pattern(
            self, 'ping -c 3 10.0.2.2', '3 packets received')
        self.power_off()

    def test_uefi(self):
        """TF-A and EDK2, from EL3 to the UEFI shell"""
        firmware = self.archive_extract(self.ASSET_EDK2, member='RPI_EFI.fd')
        dtb = self.archive_extract(self.ASSET_EDK2,
                                   member='bcm2712-rpi-5-b.dtb')
        self.set_machine('raspi5b')
        self.vm.set_console()
        self.vm.add_args('-M', 'secure=on,dtb-address=0x1f0000',
                         '-bios', firmware, '-dtb', dtb,
                         '-drive', f'if=sd,format=raw,file={self.rootfs()}')
        self.vm.launch()
        wait_for_console_pattern(self, 'BL31: Built')
        # It reads keys once it counts the seconds down, with a dot each
        wait_for_console_pattern(self, 'ENTER (boot).')
        # F1 on a VT100 terminal, without the Enter that would boot
        self.vm.console_socket.sendall(b'\x1bOP')
        wait_for_console_pattern(self, 'Shell>')
        # The card's file system is one that EDK2 can't read
        exec_command_and_wait_for_pattern(self, 'map -r', '/SD(0x0)')


if __name__ == '__main__':
    LinuxKernelTest.main()
