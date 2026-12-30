# SPDX-License-Identifier: GPL-2.0-or-later
#
# Boot real firmware with -bios, as the Raspberry Pi firmware would: TF-A's
# rpi5 BL31 starting the bare-metal guests at EL2 and serving their PSCI
# calls, then Linux, U-Boot and Linux through it, and the EDK2 port to its
# UEFI shell, without storage and from an SD card. Runs from 'make
# check-firmware', which builds and fetches the firmware at pinned
# versions (scripts/firmware) and points FIRMWARE at it; skipped otherwise.

import json
import lzma
import os
import select
import shutil
import socket
import struct
import subprocess
import tempfile
import threading
import time
import unittest
from pathlib import Path

import fdt
from test_dtb import FIRMWARE_ARGS
from test_hello import GUEST, QEMU, TIMEOUT, boot
from test_suite import (DT_MODES, DTS, MOVE_EVERY, SUITE, SuiteChecks,
                        moving, replaying, run_suite)

FIRMWARE = Path(os.environ.get("FIRMWARE", "/nonexistent"))
BL31 = FIRMWARE / "bl31.bin"
UBOOT = FIRMWARE / "u-boot.bin"
EDK2 = FIRMWARE / "RPI_EFI.fd"
EDK2_DTB = FIRMWARE / "edk2" / "bcm2712-rpi-5-b.dtb"
KERNEL = FIRMWARE / "kernel_2712.img"
MODULES = FIRMWARE / "modules"
MAINLINE_KERNEL = FIRMWARE / "linux" / "Image"
FIRMWARE_DTB = FIRMWARE / "bcm2712-rpi-5-b.dtb"

# What TF-A prints each time it starts
TFA_BANNER = "NOTICE:  BL31: v2.16.0(release)"

# The suite's tests for EL3, which runs TF-A here
EL3_ONLY = {"timer/secure-physical", "gic/security-groups"}

# The end of a Linux boot without storage: the root file system's device
# never appears
CMDLINE = "console=ttyAMA10,115200 root=/dev/mmcblk0p2 rootwait"
ROOT_WAIT = "Waiting for root device /dev/mmcblk0p2..."

# Where U-Boot finds the kernel: a -device loader image, clear of U-Boot,
# the device tree and booti's decompression buffer (kernel_comp_addr_r)
UBOOT_KERNEL_ADDR = 0x10000000

# Linux and the UEFI shell take longer than the bare-metal guests
BOOT_TIMEOUT = 180

# F1 on a VT100 terminal, which EDK2 reads as its shell's hotkey
F1 = "\x1bOP"

# A card to boot from: 4 GiB, an SDHC card (sparse; QEMU's cards are a
# power of 2 in size), with one ext4 partition from 1 MiB, the root file
# system, whose /boot holds the kernel and the extlinux.conf U-Boot follows
SD_SIZE = 4 << 30
SD_ROOT_START = 2048                    # in 512-byte sectors
SD_ROOT_SIZE = 48 << 20
SD_CMDLINE = "console=ttyAMA10,115200 root=/dev/mmcblk0p1 rootwait"
SD_FOUND = "mmc0: new high speed SDHC card at address"
# Where these boots end: the root has no init to run
ROOT_MOUNTED = "VFS: Mounted root (ext4 filesystem) readonly on device 179:1."

# The PCIe test: behind a switch on PCIe1, an NVMe drive whose root file
# system has the /init (tests/guest/linux/pcie.c) and the igb modules, and
# an igb Ethernet controller whose frames go over a UDP socket to the test
PCIE_INIT = GUEST.with_name("pcie.elf")
PCIE_MODULES = ("i2c-algo-bit.ko", "igb.ko")
PCIE_CMDLINE = "console=ttyAMA10,115200 root=/dev/nvme0n1 rootwait init=/init"
# QEMU's igb starts its link's negotiation, 0.5 s, over with each move
PCIE_MOVE_EVERY = 1.5
PCIE_ROOT_SIZE = 16 << 20
PCIE_ROOT_MOUNTED = ("VFS: Mounted root (ext4 filesystem) readonly on "
                     "device 259:0.")

# The frames the Ethernet tests exchange (tests/guest/linux/net.h)
ETH_TYPE = b"\x88\xb5"
ETH_TEST_MAC = bytes.fromhex("525400000001")

# The RP1 test: a USB drive whose root file system has the /init
# (tests/guest/linux/rp1.c), on the firmware's tree with UART0 enabled, as
# dtparam=uart0 does, which is the console. The rates are those of the
# tree's assigned-clock-rates, and for clk_uart and pll_sys the RP1's own.
RP1_INIT = GUEST.with_name("rp1.elf")
RP1_NODE = "/axi/pcie@1000120000/rp1"
# The kernel limits how much a program logs, unless told not to
RP1_MAC = "52:54:00:52:50:31"
RP1_CMDLINE = ("console=ttyAMA0,115200 printk.devkmsg=on root=/dev/sda rw "
               "rootwait init=/init")
RP1_ROOT_SIZE = 16 << 20
RP1_MODULES = ("i2c-designware-core.ko", "i2c-designware-platform.ko",
               "i2c-dev.ko", "spi-dw.ko", "spi-dw-mmio.ko", "spidev.ko",
               "rp1-adc.ko", "pwm-fan.ko", "sdhci-of-dwcmshc.ko")
# What the EEPROM on I2C1 holds, and where the /init copies it to
RP1_EEPROM_TEXT = b"raspi5b rp1 eeprom, a text longer than the FIFOs\0"
RP1_EEPROM_SIZE = 4096
RP1_EEPROM_COPY = 0x200
# The size of the flash on SPI0, whose first page the /init programs
RP1_FLASH_SIZE = 1 << 20
RP1_FLASH_PAGE = bytes(range(256))
# The SD card on SDIO0, whose first sector the /init copies to the second
RP1_CARD_SECTOR = b"raspi5b rp1 card".ljust(512, b"\0")
RP1_CARD_SIZE = 4 << 20
# The SoC is warm enough for the fan to run at 125/255, by an inverted signal
RP1_SOC_TEMPERATURE = 65000
RP1_FAN_DUTY = 1000000 - 125 * 1000000 // 255
RP1_CLOCKS = {
    "pll_sys_core": 1000000000,
    "pll_audio_core": 1536000001,         # its 24-bit fraction rounds
    "pll_sys": 200000000,
    "pll_sys_sec": 125000000,
    "clk_sys": 200000000,
    "clk_eth": 125000000,
    "clk_eth_tsu": 50000000,
    "clk_uart": 50000000,
    "clk_sdio_timer": 1000000,
}

# What the machine changes in the firmware's tree, checked in
FIXUPS = Path(__file__).with_name("raspi5b-firmware-fixups.txt")
# The devices it leaves enabled there
ENABLED = Path(__file__).with_name("raspi5b-firmware-enabled.txt")


def command_line(dtb):
    """The kernel's command line as the firmware builds it: the tree's
    bootargs, its own arguments, then cmdline.txt's, which -append plays,
    two spaces apart"""
    parts = [FIRMWARE_ARGS, CMDLINE]
    if dtb:
        bootargs = fdt.load(dtb)["/chosen"]["bootargs"]
        parts.insert(0, bootargs.rstrip(b"\0").decode())
    return "  ".join(parts)


def copy_modules(names, root):
    """Put the kernel modules @names in /lib/modules of the tree @root."""
    directory = root / "lib/modules"
    directory.mkdir(parents=True)
    for name in names:
        with lzma.open(MODULES / f"{name}.xz") as src:
            (directory / name).write_bytes(src.read())


def make_sd_card(path):
    """Write the card to boot from at @path."""
    root = path.parent / "root"
    (root / "boot/extlinux").mkdir(parents=True)
    shutil.copy(KERNEL, root / "boot")
    (root / "boot/extlinux/extlinux.conf").write_text(
        "default linux\n"
        "label linux\n"
        f"    kernel /boot/{KERNEL.name}\n"
        f"    append {SD_CMDLINE}\n")
    fs = path.parent / "root.img"
    with open(fs, "wb") as f:
        f.truncate(SD_ROOT_SIZE)
    subprocess.run(["mkfs.ext4", "-q", "-F", "-d", str(root), str(fs)],
                   check=True)
    mbr = bytearray(512)
    mbr[446 + 4] = 0x83                                 # Linux
    mbr[446 + 8:446 + 16] = struct.pack("<II", SD_ROOT_START,
                                        SD_ROOT_SIZE // 512)
    mbr[510:512] = b"\x55\xaa"
    with open(path, "wb") as card, open(fs, "rb") as src:
        card.truncate(SD_SIZE)
        card.write(mbr)
        card.seek(SD_ROOT_START * 512)
        shutil.copyfileobj(src, card)


def converse(args, script, timeout=BOOT_TIMEOUT, serials=("stdio",),
             moves=None, move_every=MOVE_EVERY):
    """Run QEMU with its console on stdio, following @script, and return
    (whether the last step's text appeared, the console output).

    @script is a list of (expect, send, every) steps: once the output since
    the previous step shows @expect, @send is typed, and typed again every
    @every seconds, if given, until the next step's @expect shows. A
    callable @send is called instead. The last
    step's @expect ends the run. @serials are QEMU's -serial backends, one
    of them the console's. @moves is a file to count the moves in of a
    machine that moves to a new QEMU every @move_every seconds (moving.py).
    """
    cmd = [str(QEMU), "-display", "none", "-monitor", "none",
           *(arg for serial in serials for arg in ("-serial", serial)), *args]
    if moves:
        cmd = [*moving(moves, move_every), *cmd, "-rtc", "clock=vm"]
    out, mark, step, reached = b"", 0, 0, False
    repeat, sent = None, 0.0
    deadline = time.monotonic() + timeout
    with subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT) as proc:
        try:
            while not reached and time.monotonic() < deadline:
                ready, _, _ = select.select([proc.stdout], [], [], 0.1)
                if ready:
                    data = os.read(proc.stdout.fileno(), 65536)
                    if not data:
                        break
                    out += data
                expect, send, every = script[step]
                if expect.encode() in out[mark:]:
                    if step == len(script) - 1:
                        reached = True
                        break
                    mark, step = len(out), step + 1
                    if callable(send):
                        repeat = None
                        send()
                        continue
                    repeat = (send.encode(), every) if every else None
                    proc.stdin.write(send.encode())
                    proc.stdin.flush()
                    sent = time.monotonic()
                elif repeat and time.monotonic() - sent >= repeat[1]:
                    proc.stdin.write(repeat[0])
                    proc.stdin.flush()
                    sent = time.monotonic()
        finally:
            proc.kill()
    return reached, out.decode(errors="replace")


def replay(test, args, tmp):
    """Record a run of a machine that ends by itself, replay it, check that
    the console's output is the same, and return it."""
    outs = []
    for mode in ("record", "replay"):
        run = subprocess.run([str(QEMU), "-display", "none",
                              "-monitor", "none", "-serial", "stdio", *args,
                              *replaying(mode, tmp / "replay.log")],
                             stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, timeout=BOOT_TIMEOUT,
                             check=False)
        outs.append(run.stdout.decode(errors="replace"))
        test.assertEqual(run.returncode, 0, outs[-1])
    test.assertEqual(*outs)
    return outs[0]


@unittest.skipUnless(os.environ.get("FIRMWARE"),
                     "run through 'make check-firmware'")
@unittest.skipUnless(QEMU.exists() and GUEST.exists() and SUITE.exists(),
                     "build QEMU and the guests first (make build guest)")
@unittest.skipUnless(shutil.which("dtc"),
                     "needs dtc (device-tree-compiler)")
class TfaTest(SuiteChecks, unittest.TestCase):
    """TF-A's PSCI in place of QEMU's. Its rpi5 port counts on all four
    cores, so these tests run with the default -smp 4."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp())
        cls.addClassCleanup(shutil.rmtree, cls.tmp)
        cls.dtb = cls.tmp / "bcm2712-min.dtb"
        subprocess.run(["dtc", "-q", "-I", "dts", "-O", "dtb",
                        "-o", cls.dtb, DTS], check=True)

    def test_hello(self):
        status, out = boot("-M", "raspi5b,secure=on", "-bios", str(BL31))
        self.assertEqual(status, 0, out)
        self.assertIn(TFA_BANNER, out)
        self.assertIn("raspi5b: core 0 up at EL2, MPIDR 0x0000000081000000, "
                      "CNTFRQ 54000000 Hz", out)
        self.assertIn("raspi5b: PSCI 1.1", out)
        for core in (1, 2, 3):
            self.assertIn(f"raspi5b: core {core} online, "
                          f"MPIDR 0x00000000{0x81000000 | core << 8:08x}", out)
        self.assertIn("raspi5b: PSCI SYSTEM_OFF", out)
        self.assertNotIn("SYSTEM_OFF returned", out)

    def test_suite(self):
        dtbs = {"builtin": None, "file": self.dtb, "none": "none"}
        for mode in DT_MODES:
            with self.subTest(dt=mode):
                run = run_suite(dtb=dtbs[mode], bios=BL31)
                skipped = set(EL3_ONLY)
                if mode == "none":
                    skipped.add("platform/device-tree")
                self.check(run, skipped)
                self.assertIn("# EL2, 4 cores", run.out)

    def test_resets(self):
        """Each reset the suite asks for starts TF-A again, which starts
        the suite again, as on hardware."""
        run = run_suite(bios=BL31)
        self.assertExited(run)
        out = run.out
        self.assertIn("# pm 0x107d200000 (dt), boot 1, reset status 0x1000",
                      out)
        for boot_nr in (2, 3):
            self.assertIn(f"# boot {boot_nr}: mbox/tryboot reset", out)
        self.assertIn("# boot 4: pm/watchdog-reset reset", out)
        for boot_nr in range(5, 9):
            self.assertIn(f"# boot {boot_nr}: reset/system-reset reset", out)
        self.assertNotIn("boot 9", out)
        self.assertEqual(out.count(TFA_BANNER), 8, out)


@unittest.skipUnless(os.environ.get("FIRMWARE"),
                     "run through 'make check-firmware'")
@unittest.skipUnless(QEMU.exists(), "build QEMU first (make build)")
class BootTest(unittest.TestCase):
    """The Pi 5's boot chains, from TF-A (or EDK2's own) to an operating
    system's first need for storage, on the built-in device tree and on
    the one the firmware ships"""

    def assertLinuxBooted(self, out, dtb):
        self.assertIn("Machine model: Raspberry Pi 5 Model B Rev 1.0", out)
        self.assertIn("psci: PSCIv1.1 detected in firmware.", out)
        self.assertIn("smp: Brought up 1 node, 4 CPUs", out)
        self.assertIn(f"Kernel command line: {command_line(dtb)}", out)
        self.assertIn("KASLR enabled", out)
        for line in out.splitlines():
            self.assertNotRegex(line, r"WARNING|Oops|BUG:|Call trace|"
                                      r"firmware out-of-date")

    def test_device_tree(self):
        """The firmware's own tree, booted as the firmware boots it, gets
        the changes checked in"""
        tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, tmp)
        out = tmp / "fixed.dtb"
        subprocess.run([str(QEMU), "-M", f"raspi5b,secure=on,dumpdtb={out}",
                        "-display", "none", "-bios", str(BL31),
                        "-kernel", str(KERNEL), "-dtb", str(FIRMWARE_DTB),
                        "-append", CMDLINE],
                       stdin=subprocess.DEVNULL, capture_output=True,
                       check=True, timeout=TIMEOUT)
        expected = [line for line in FIXUPS.read_text().splitlines()
                    if not line.startswith("#")]
        self.assertEqual(fdt.diff(fdt.load(FIRMWARE_DTB), fdt.load(out)),
                         expected)
        # A device that newer firmware adds needs a model, or a place in
        # raspi5b_unmodelled_compatibles
        expected = [line for line in ENABLED.read_text().splitlines()
                    if not line.startswith("#")]
        self.assertEqual(fdt.enabled(fdt.load(out)), expected)

    def test_linux(self):
        """The firmware's own chain: TF-A enters the kernel at EL2"""
        for dtb in (None, FIRMWARE_DTB):
            with self.subTest(dtb=dtb and dtb.name):
                args = ["-M", "raspi5b,secure=on", "-bios", str(BL31),
                        "-kernel", str(KERNEL), "-append", CMDLINE]
                if dtb:
                    args += ["-dtb", str(dtb)]
                reached, out = converse(args, [(ROOT_WAIT, None, None)])
                self.assertTrue(reached, out)
                self.assertIn(TFA_BANNER, out)
                self.assertIn("CPU: All CPU(s) started at EL2", out)
                self.assertLinuxBooted(out, dtb)

    def test_u_boot_linux(self):
        """TF-A enters U-Boot, which boots the kernel with booti"""
        for dtb in (None, FIRMWARE_DTB):
            with self.subTest(dtb=dtb and dtb.name):
                args = ["-M", "raspi5b,secure=on", "-bios", str(BL31),
                        "-kernel", str(UBOOT), "-append", CMDLINE,
                        "-device", f"loader,file={KERNEL},"
                        f"addr={UBOOT_KERNEL_ADDR:#x},force-raw=on"]
                if dtb:
                    args += ["-dtb", str(dtb)]
                reached, out = converse(args, [
                    ("Hit any key to stop autoboot", "\r", None),
                    ("U-Boot> ", f"booti {UBOOT_KERNEL_ADDR:#x} - "
                                 "${fdt_addr}\r", None),
                    (ROOT_WAIT, None, None),
                ])
                self.assertTrue(reached, out)
                self.assertIn(TFA_BANNER, out)
                self.assertIn("U-Boot 2026.10", out)
                self.assertIn("RPI 5 Model B (0xb04170)", out)
                self.assertIn("Starting kernel ...", out)
                self.assertLinuxBooted(out, dtb)

    def test_edk2_shell(self):
        """The EDK2 release as its config.txt boots it: its image as the
        armstub and its device tree at 0x1f0000. F1 in the boot countdown
        starts the UEFI shell, which answers a command."""
        args = ["-M", "raspi5b,secure=on,dtb-address=0x1f0000",
                "-bios", str(EDK2), "-dtb", str(EDK2_DTB)]
        reached, out = converse(args, [
            ("F1 (shell)", F1, 0.5),
            ("Shell>", "ver\r", None),
            ("UEFI v2.70 (worproject, 0x00010000)", None, None),
        ])
        self.assertTrue(reached, out)
        self.assertIn("UEFI firmware (version v0.3", out)
        self.assertIn("UEFI Interactive Shell", out)


@unittest.skipUnless(os.environ.get("FIRMWARE"),
                     "run through 'make check-firmware'")
@unittest.skipUnless(QEMU.exists(), "build QEMU first (make build)")
@unittest.skipUnless(shutil.which("mkfs.ext4"), "needs mkfs.ext4 (e2fsprogs)")
class SdBootTest(unittest.TestCase):
    """The boot chains with a card in the SD card slot: Linux mounts its
    root file system from it, U-Boot loads Linux from it as its
    extlinux.conf says, and EDK2 finds its partition"""

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp())
        cls.addClassCleanup(shutil.rmtree, cls.tmp)
        cls.card = cls.tmp / "sd.img"
        make_sd_card(cls.card)

    def sd_args(self):
        # snapshot=on: no boot changes the card for the next
        return ["-drive", f"if=sd,file={self.card},format=raw,snapshot=on"]

    def assertRootMounted(self, reached, out):
        """Linux found the card and mounted the root file system from
        it, with no warning on the way there"""
        self.assertTrue(reached, out)
        out = out[:out.index(ROOT_MOUNTED)]
        self.assertIn("mmc0: SDHCI controller on 1000fff000.mmc", out)
        self.assertIn(SD_FOUND, out)
        self.assertIn(" mmcblk0: p1\n", out.replace("\r\n", "\n"))
        for line in out.splitlines():
            self.assertNotRegex(line, r"WARNING|Oops|BUG:|Call trace")

    def test_linux(self):
        """TF-A enters the kernel, which mounts its root from the card"""
        for dtb in (None, FIRMWARE_DTB):
            with self.subTest(dtb=dtb and dtb.name):
                args = ["-M", "raspi5b,secure=on", "-bios", str(BL31),
                        "-kernel", str(KERNEL), "-append", SD_CMDLINE,
                        *self.sd_args()]
                if dtb:
                    args += ["-dtb", str(dtb)]
                self.assertRootMounted(*converse(args,
                                                 [(ROOT_MOUNTED, None, None)]))

    def test_linux_d0(self):
        """The same on the D0 stepping"""
        reached, out = converse(["-M", "raspi5b,soc-stepping=d0",
                                 "-kernel", str(KERNEL),
                                 "-append", SD_CMDLINE, *self.sd_args()],
                                [(ROOT_MOUNTED, None, None)])
        self.assertRootMounted(reached, out)
        self.assertIn("Machine model: Raspberry Pi 5 Model B Rev 1.1", out)

    def test_replay(self):
        """A recorded boot from the card, to the panic at the lack of an
        init, replays bit for bit"""
        out = replay(self, ["-M", "raspi5b", "-kernel", str(KERNEL),
                            "-append", f"{SD_CMDLINE} panic=-1", "-no-reboot",
                            "-nic", "none", *self.sd_args()], self.tmp)
        self.assertRootMounted(ROOT_MOUNTED in out, out)
        self.assertIn("KASLR enabled", out)

    def test_u_boot(self):
        """U-Boot boots by itself from the card: its extlinux.conf, the
        kernel it names, and the root file system beside them"""
        for dtb in (None, FIRMWARE_DTB):
            with self.subTest(dtb=dtb and dtb.name):
                args = ["-M", "raspi5b,secure=on", "-bios", str(BL31),
                        "-kernel", str(UBOOT), *self.sd_args()]
                if dtb:
                    args += ["-dtb", str(dtb)]
                reached, out = converse(args, [(ROOT_MOUNTED, None, None)])
                self.assertIn("MMC:   mmc@fff000: 0", out)
                self.assertIn("with extlinux", out)
                self.assertIn(f"Retrieving file: /boot/{KERNEL.name}", out)
                self.assertIn(f"Kernel command line: {SD_CMDLINE}", out)
                self.assertRootMounted(reached, out)

    def test_edk2(self):
        """The EDK2 release maps the card and its partition"""
        args = ["-M", "raspi5b,secure=on,dtb-address=0x1f0000",
                "-bios", str(EDK2), "-dtb", str(EDK2_DTB), *self.sd_args()]
        reached, out = converse(args, [
            ("F1 (shell)", F1, 0.5),
            ("Shell>", "map -r\r", None),
            ("Shell>", None, None),
        ])
        self.assertTrue(reached, out)
        mapped = out[out.rindex("map -r"):]
        self.assertIn("/SD(0x0)", mapped)
        self.assertIn(f"/HD(1,MBR,0x00000000,{SD_ROOT_START:#x},"
                      f"{SD_ROOT_SIZE // 512:#x})", mapped)


class EthEcho:
    """The other end of an Ethernet controller's link: a UDP socket that
    QEMU's dgram network backend sends the guest's frames to, which
    answers each ping frame of the guest program @name with a pong"""

    def __init__(self, test, name):
        self.ping = f"raspi5b {name} ping".encode()
        self.pong = f"raspi5b {name} pong".encode()
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        test.addCleanup(self.sock.close)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.settimeout(0.5)
        # A free port for QEMU's end
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
            probe.bind(("127.0.0.1", 0))
            self.qemu_port = probe.getsockname()[1]
        self.pings = 0
        self.stop = threading.Event()
        self.thread = threading.Thread(target=self.serve, daemon=True)
        self.thread.start()
        test.addCleanup(self.close)

    def close(self):
        """Stop the thread before the socket goes from under it."""
        self.stop.set()
        self.thread.join()
        self.sock.close()

    def netdev(self):
        return ("dgram,id=net0,"
                "local.type=inet,local.host=127.0.0.1,"
                f"local.port={self.qemu_port},"
                "remote.type=inet,remote.host=127.0.0.1,"
                f"remote.port={self.sock.getsockname()[1]}")

    def serve(self):
        while not self.stop.is_set():
            try:
                frame, addr = self.sock.recvfrom(2048)
            except socket.timeout:
                continue
            if frame[12:14] != ETH_TYPE or \
               not frame[14:].startswith(self.ping):
                continue
            self.pings += 1
            reply = frame[6:12] + ETH_TEST_MAC + ETH_TYPE + self.pong
            self.sock.sendto(reply.ljust(60, b"\0"), addr)


@unittest.skipUnless(os.environ.get("FIRMWARE"),
                     "run through 'make check-firmware'")
@unittest.skipUnless(QEMU.exists() and PCIE_INIT.exists(),
                     "build QEMU and the guests first (make build guest)")
@unittest.skipUnless(shutil.which("mkfs.ext4"), "needs mkfs.ext4 (e2fsprogs)")
class PcieTest(unittest.TestCase):
    """Linux on PCIe1, the external connector: behind a PCIe switch, it
    runs from an NVMe drive's root file system, and an igb Ethernet
    controller sends and receives frames, with their MSIs through MIP1"""

    def make_root(self, path, crash=False):
        root = path.parent / "root"
        (root / "dev").mkdir(parents=True)
        shutil.copy(PCIE_INIT, root / "init")
        copy_modules(PCIE_MODULES, root)
        if crash:
            (root / "crash").touch()
        with open(path, "wb") as f:
            f.truncate(PCIE_ROOT_SIZE)
        subprocess.run(["mkfs.ext4", "-q", "-F", "-d", str(root), str(path)],
                       check=True)

    def test_nvme_root_and_network(self):
        self.boot()

    def test_moving(self):
        """The same as the machine moves from QEMU to QEMU"""
        self.boot(moving=True)

    def test_replay(self):
        """A recorded run replays bit for bit: the drive's completions and
        the frames received come at the same instructions. The kernel's
        panic ends it, as QEMU can't record a drive's shutdown: the NVMe
        controller waits for its flush, which replay completes later"""
        self.boot(replayed=True)

    def boot(self, moving=False, replayed=False):
        tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, tmp)
        self.make_root(tmp / "root.img", crash=replayed)
        echo = EthEcho(self, "pcie")
        image = f"file={tmp / 'root.img'},format=raw"
        drives = ["-drive", f"if=none,id=root,{image}"]
        if replayed:
            drives = ["-drive", f"if=none,id=file,{image},snapshot=on",
                      "-drive", "if=none,id=root,driver=blkreplay,image=file",
                      "-object", "filter-replay,id=replay,netdev=net0"]
        args = ["-M", "raspi5b", "-m", "1G", "-kernel", str(KERNEL),
                "-append", PCIE_CMDLINE,
                "-device", "x3130-upstream,id=up,bus=pcie1.0",
                "-device", "xio3130-downstream,id=dn0,bus=up,chassis=8,slot=0",
                "-device", "xio3130-downstream,id=dn1,bus=up,chassis=8,slot=1",
                *drives,
                "-device", "nvme,drive=root,serial=raspi5b,bus=dn0",
                "-netdev", echo.netdev(),
                "-device", "igb,netdev=net0,bus=dn1"]
        moves = tmp / "moves" if moving else None
        if replayed:
            args[args.index(PCIE_CMDLINE)] += " panic=-1"
            out = replay(self, [*args, "-no-reboot"], tmp)
            self.assertIn("pcie: exiting", out)
            out = out[:out.index("pcie: exiting")]
        else:
            reached, out = converse(args, [("pcie: powering off", None, None)],
                                    moves=moves, move_every=PCIE_MOVE_EVERY)
            self.assertTrue(reached, out)
        if moving:
            self.assertGreater(int(moves.read_text()), 1)
        out = out.replace("\r\n", "\n")
        self.assertIn("brcm-pcie 1000110000.pcie: link up, 2.5 GT/s PCIe x1",
                      out)
        self.assertIn("PCIe Switch Upstream Port", out)
        self.assertIn("nvme nvme0: pci function 0001:03:00.0", out)
        self.assertIn(PCIE_ROOT_MOUNTED, out)
        self.assertIn("pcie: running from the root file system", out)
        self.assertIn("igb 0001:04:00.0: Intel(R) Gigabit Ethernet Network "
                      "Connection", out)
        self.assertRegex(out, r"igb: eth\d NIC Link is Up 1000 Mbps")
        self.assertIn("pcie: received raspi5b pcie pong", out)
        self.assertGreater(echo.pings, 0)
        for line in out.splitlines():
            self.assertNotRegex(line, r"WARNING|Oops|BUG:|Call trace")


@unittest.skipUnless(os.environ.get("FIRMWARE"),
                     "run through 'make check-firmware'")
@unittest.skipUnless(QEMU.exists() and RP1_INIT.exists(),
                     "build QEMU and the guests first (make build guest)")
@unittest.skipUnless(shutil.which("fdtput"), "needs fdtput")
@unittest.skipUnless(shutil.which("mkfs.ext4"), "needs mkfs.ext4 (e2fsprogs)")
class Rp1Test(unittest.TestCase):
    """Linux on the RP1, behind PCIe2: GPIO output and interrupts on the
    40-pin header, an EEPROM on I2C1, a drive on one USB controller as the
    root file system and a keyboard on the other, and frames both ways over
    Ethernet"""

    def make_root(self, path, modules):
        root = path.parent / "root"
        for name in ("dev", "debug", "sys"):
            (root / name).mkdir(parents=True)
        shutil.copy(RP1_INIT, root / "init")
        if modules:
            copy_modules(modules, root)
        (root / "written").write_text("not yet")
        with open(path, "wb") as f:
            f.truncate(RP1_ROOT_SIZE)
        subprocess.run(["mkfs.ext4", "-q", "-F", "-d", str(root), str(path)],
                       check=True)

    def qmp(self, path, *commands):
        """Run @commands through the QMP socket at @path; the last's result.
        A machine that is just moving has none: ask its next QEMU."""
        deadline = time.monotonic() + TIMEOUT
        while True:
            try:
                return self.qmp_once(path, *commands)
            except (OSError, json.JSONDecodeError):
                if time.monotonic() > deadline:
                    raise
                time.sleep(0.05)

    def qmp_once(self, path, *commands):
        with socket.socket(socket.AF_UNIX) as sock:
            sock.settimeout(TIMEOUT)
            sock.connect(str(path))
            with sock.makefile("rw") as qmp:
                qmp.readline()
                for command, arguments in (("qmp_capabilities", {}),
                                           *commands):
                    qmp.write(json.dumps({"execute": command,
                                          "arguments": arguments}) + "\n")
                    qmp.flush()
                    reply = {"event": None}
                    while "event" in reply:     # it stops, as it moves
                        reply = json.loads(qmp.readline())
                    self.assertIn("return", reply)
        return reply["return"]

    def press_a(self, path):
        """Press and release A"""
        self.qmp(path, ("send-key",
                        {"keys": [{"type": "qcode", "data": "a"}]}))

    def check_fan(self, tmp):
        """Look at the fan's signal, then go on to the keyboard"""
        self.assertAlmostEqual(
            self.qmp(tmp / "qmp", ("qom-get", {"path": "/machine/rp1/pwm[1]",
                                               "property": "duty3"})),
            RP1_FAN_DUTY, delta=1000)
        self.press_a(tmp / "qmp")

    def machine(self, tmp, kernel, modules=()):
        """The arguments for @kernel on a machine with devices on the RP1,
        and the peer of its network"""
        self.make_root(tmp / "root.img", modules)
        (tmp / "eeprom.img").write_bytes(
            RP1_EEPROM_TEXT.ljust(RP1_EEPROM_SIZE, b"\xff"))
        (tmp / "flash.img").write_bytes(b"\xff" * RP1_FLASH_SIZE)
        echo = EthEcho(self, "rp1")
        return ["-M", "raspi5b", "-m", "1G", "-kernel", str(kernel),
                "-qmp", f"unix:{tmp / 'qmp'},server=on,wait=off",
                "-drive", f"if=none,id=eeprom,file={tmp / 'eeprom.img'},"
                          "format=raw",
                "-device", "at24c-eeprom,bus=rp1-i2c1,address=0x50,"
                           f"rom-size={RP1_EEPROM_SIZE},drive=eeprom",
                "-drive", f"if=none,id=flash,file={tmp / 'flash.img'},"
                          "format=raw",
                "-device", "w25q80bl,bus=rp1-spi0,cs=0,drive=flash",
                "-device", "usb-kbd,bus=usb-bus.0",
                "-drive", f"if=none,id=root,file={tmp / 'root.img'},"
                          "format=raw",
                "-device", "usb-storage,bus=usb-bus.1,drive=root",
                "-netdev", echo.netdev(),
                "-net", f"nic,netdev=net0,macaddr={RP1_MAC}"], echo

    def check(self, tmp, echo, out):
        """What both kernels do with that machine's devices"""
        self.assertIn("rp1: GPIO output works", out)
        self.assertIn("rp1: GPIO interrupts work", out)
        self.assertIn("new SuperSpeed USB device number 2 using xhci-hcd", out)
        self.assertIn("VFS: Mounted root (ext4 filesystem) on device 8:0.",
                      out)
        self.assertIn("rp1: the USB keyboard works", out)
        self.assertIn("rp1: the EEPROM works", out)
        self.assertEqual(
            (tmp / "eeprom.img").read_bytes()
            [RP1_EEPROM_COPY:][:len(RP1_EEPROM_TEXT)], RP1_EEPROM_TEXT)
        written = subprocess.run(["debugfs", "-R", "cat /written",
                                  str(tmp / "root.img")],
                                 capture_output=True, check=True)
        self.assertEqual(written.stdout, b"raspi5b rp1 wrote this\n")
        self.assertRegex(out, r"macb 1f00100000.ethernet eth0: Cadence GEM "
                              r"rev 0x00070109 at 0x1f00100000 .*"
                              rf"\({RP1_MAC}\)")
        self.assertIn("eth0: Link is Up - 1Gbps/Full", out)
        self.assertIn("rp1: received raspi5b rp1 pong", out)
        self.assertGreater(echo.pings, 0)
        for line in out.splitlines():
            self.assertNotRegex(line, r"WARNING|Oops|BUG:|Call trace")

    def test_mainline(self):
        self.boot_mainline()

    def test_mainline_moving(self):
        """The same as the machine moves from QEMU to QEMU"""
        self.boot_mainline(moving=True)

    def test_devices(self):
        self.boot_vendor()

    def test_devices_moving(self):
        """The same as the machine moves from QEMU to QEMU"""
        self.boot_vendor(moving=True)

    def boot_mainline(self, moving=False):
        """The machine's own device tree and mainline Linux's drivers. The
        rates are the RP1's own: that tree asks for none."""
        tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, tmp)
        args, echo = self.machine(tmp, MAINLINE_KERNEL)
        reached, out = converse(
            [*args, "-append", RP1_CMDLINE.replace("ttyAMA0", "ttyAMA10")],
            [("rp1: waiting for a key", lambda: self.press_a(tmp / "qmp"),
              None),
             ("rp1: powering off", None, None)],
            moves=tmp / "moves" if moving else None)
        self.assertTrue(reached, out)
        if moving:
            self.assertGreater(int((tmp / "moves").read_text()), 3)
        out = out.replace("\r\n", "\n")
        self.assertIn("rp1_pci 0002:01:00.0: enabling device", out)
        for clock in ("pll_sys", "clk_sys", "clk_eth", "clk_uart"):
            self.assertRegex(out, rf"rp1: {clock} {RP1_CLOCKS[clock]}\b")
        self.assertRegex(out, r"PHY \[1f00100000.ethernet-ffffffff:01\] "
                              r"driver \[Broadcom BCM54210E\]")
        self.check(tmp, echo, out)

    def boot_vendor(self, moving=False):
        """Raspberry Pi OS's kernel on the firmware's tree, with the clocks
        at the rates that tree asks for, a flash on SPI0, an SD card on
        SDIO0, the ADC, the fan on PWM1, and UART0 as the console and as a
        terminal"""
        tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, tmp)
        dtb = tmp / "rp1.dtb"
        shutil.copy(FIRMWARE_DTB, dtb)
        for node in ("serial@30000", "i2c@74000", "spi@50000", "pwm@9c000",
                     "mmc@180000", "sdio_clk0@b0004"):
            subprocess.run(["fdtput", "-t", "s", str(dtb),
                            f"{RP1_NODE}/{node}", "status", "okay"],
                           check=True)
        subprocess.run(["fdtput", "-t", "s", str(dtb), "/cooling_fan",
                        "status", "okay"], check=True)
        card = tmp / "card.img"
        card.write_bytes(RP1_CARD_SECTOR.ljust(RP1_CARD_SIZE, b"\0"))
        args, echo = self.machine(tmp, KERNEL, RP1_MODULES)
        args += ["-dtb", str(dtb), "-append", RP1_CMDLINE,
                 "-drive", f"if=none,id=card,file={card},format=raw",
                 "-device", "sd-card,bus=rp1-sdio0,drive=card",
                 "-global", "bcm2711-avs-monitor.temperature="
                            f"{RP1_SOC_TEMPERATURE}"]
        reached, out = converse(
            args, [("rp1: waiting for a key", lambda: self.check_fan(tmp),
                    None),
                   ("rp1: waiting for a line", "raspi5b rp1 ping\n", None),
                   ("rp1: powering off", None, None)],
            serials=("null", "null", "stdio"),
            moves=tmp / "moves" if moving else None)
        self.assertTrue(reached, out)
        if moving:
            self.assertGreater(int((tmp / "moves").read_text()), 3)
        out = out.replace("\r\n", "\n")
        self.assertIn("rp1 0002:01:00.0: chip_id 0x20001927", out)
        for clock, rate in RP1_CLOCKS.items():
            self.assertRegex(out, rf"rp1: {clock} {rate}\b")
        for hcd in (0, 1):
            self.assertRegex(out, rf"xhci-hcd xhci-hcd.{hcd}: "
                                  r"xHCI Host Controller")
        self.assertIn("rp1: the flash works", out)
        self.assertEqual(
            (tmp / "flash.img").read_bytes()[:len(RP1_FLASH_PAGE)],
            RP1_FLASH_PAGE)
        # The ADC resolves half a degree; its inputs are at 0 V
        self.assertRegex(out, r"rp1: temp1_input 2(4[5-9]|5[0-5])\d\d\b")
        for i in (1, 4):
            self.assertRegex(out, rf"rp1: in{i}_input 0\b")
        self.assertIn("rp1: the fan runs", out)
        self.assertIn("rp1: the SD card works", out)
        self.assertEqual(card.read_bytes()[:1024], 2 * RP1_CARD_SECTOR)
        self.assertRegex(out, r"PHY \[1f00100000.ethernet-ffffffff:01\] "
                              r"driver \[Broadcom BCM54213PE\]")
        self.assertEqual(out.count("raspi5b rp1 pong"), 2, out)
        self.check(tmp, echo, out)


if __name__ == "__main__":
    unittest.main()
