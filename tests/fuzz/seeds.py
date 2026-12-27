#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Write the inputs from which 'make fuzz' starts.

    seeds.py TARGET DIRECTORY

Random bytes hardly get a device going: a USB controller, say, does nothing
before it has rings and contexts in memory. So each of the generic fuzzer's
raspi5b targets starts from inputs that use its devices as a driver would,
which the fuzzer then changes, and from others that write to every register.

An input is a list of operations with SEPARATOR between them (QEMU's
tests/qtest/fuzz/generic_fuzz.c). An access names a register by the index of
its region, among those of the target in the order of their addresses, and an
offset. Memory is filled as a device reads it: each part it reads during one
access gets the next of the patterns set before.
"""

import random
import struct
import sys
from pathlib import Path

SEPARATOR = b"FUZZ"
OP_READ, OP_WRITE = 2, 3
OP_ADD_DMA_PATTERN, OP_CLEAR_DMA_PATTERNS, OP_CLOCK_STEP = 7, 8, 9
MAX_LEN = 4096                          # 'make fuzz' passes -max_len

# The RP1 sees the SoC's memory from here on
RAM = 0x10_0000_0000


def read(region, offset, size=4):
    return struct.pack("<BBB2xI", OP_READ, size.bit_length() - 1, region,
                       offset)


def write(region, offset, value, size=4):
    return struct.pack("<BBB2xIQ", OP_WRITE, size.bit_length() - 1, region,
                       offset, value & (1 << 8 * size) - 1)


def memory(*patterns):
    """What the devices read next, from the first pattern on"""
    return [bytes([OP_CLEAR_DMA_PATTERNS]),
            *(bytes([OP_ADD_DMA_PATTERN, 0, 0]) + p for p in patterns)]


def words(*values):
    return struct.pack(f"<{len(values)}I", *values)


STEP = bytes([OP_CLOCK_STEP])


def sweep(regions, size, bases=(0,)):
    """Write to and read every register of up to @size bytes at @bases in
    each of @regions, as many inputs as that takes"""
    rand = random.Random(size)
    ops = []
    for region in range(regions):
        for base in bases:
            for offset in range(base, base + size, 4):
                value = rand.choice((0xffffffff, rand.getrandbits(32),
                                     1 << rand.randrange(32)))
                ops += [write(region, offset, value), read(region, offset)]
    step = MAX_LEN // (len(ops[0]) + len(ops[1]) + 2 * len(SEPARATOR)) * 2
    return [ops[i:i + step] for i in range(0, len(ops), step)]


def rp1():
    """The clocks, GPIO, ADC, PWMs, and the RP1's own registers, with those
    of GPIO banks 1 and 2 and the atomic aliases"""
    pwm, adc, gpio, rio, pads, pcie = 2, 4, 5, 6, 7, 9
    return [
        *sweep(10, 0x80), *sweep(10, 0x40, (0x2000, 0x3000)),
        *sweep(10, 0x40, (0x4000, 0x8000)),
        # The ADC, free running to its FIFO, with an interrupt
        [write(adc, 0x18, 1), write(adc, 0x08, 0x0100000b),
         write(adc, 0x10, 0x100), write(adc, 0x00, 0x001f000b),
         STEP, STEP, read(adc, 0x0c), read(adc, 0x20), STEP,
         *[read(adc, 0x0c)] * 9, write(adc, 0x00, 0x1007), read(adc, 0x04)],
        # A PWM's channel, and all of its shadowed registers taken up
        [write(pwm, 0x08, 100), write(pwm, 0x14, 1), write(pwm, 0x18, 100),
         write(pwm, 0x20, 50), write(pwm, 0x00, 0x8000000f),
         write(pwm, 0x24, 9), write(pwm, 0x28, 100), write(pwm, 0x30, 20),
         write(pwm, 0x00, 0x8000000f), read(pwm, 0x00)],
        # A pin that is driven, with interrupts by edge and level
        [write(pcie, 0x108, 1), write(gpio, 0x04, 0x0ff00005),
         write(gpio, 0x11c, 1), write(pads, 0x04, 0x56),
         write(rio, 0x04, 1), write(rio, 0x00, 1), write(rio, 0x3000, 1),
         write(rio, 0x2000, 1), read(rio, 0x08), read(gpio, 0x00),
         write(gpio, 0x2004, 1 << 28), read(gpio, 0x124),
         read(pcie, 0x108)],
    ]


def ethernet():
    enable, start = 0x1c, 0x21c         # with the MDIO port
    setup = [write(0, 0x04, 1 << 17 | 1 << 4 | 1 << 1),
             write(0, 0x10, 1 << 30 | 24 << 16 | 1 << 11 | 7),
             write(0, 0x4c8, RAM >> 32), write(0, 0x4d4, RAM >> 32),
             write(0, 0x28, 0xffffffff)]

    def desc(buf, length, flags=0):
        return words(buf, 1 << 15 | flags | length, RAM >> 32, 0)

    used = words(0, 1 << 31 | 1 << 30, 0, 0)
    receive = words(0x20000, 0, RAM >> 32, 0)
    frame = (bytes.fromhex("ffffffffffff525400123456") + b"\x08\x00\x45\x00"
             + bytes(range(46)))

    def transmit(loopback, *patterns):
        control = start | (2 if loopback else 0)
        return [*setup, write(0, 0x1c, 0x1000), write(0, 0x18, 0x2000),
                write(0, 0x00, enable | (2 if loopback else 0)),
                *memory(*patterns), write(0, 0x00, control),
                read(0, 0x24), read(0, 0x20), read(0, 0x14)]

    return [
        *sweep(1, 0x800),
        transmit(False, desc(0x10000, 60), frame, used),
        # Back to the receiver, whose descriptors it reads as well
        transmit(True, receive, desc(0x10000, 60), frame, receive, receive,
                 used),
        transmit(True, desc(0x10000, 60), frame, receive),
        # A frame in two parts, and one with its checksums made
        transmit(False, words(0x10000, 14, RAM >> 32, 0), frame,
                 desc(0x11000, 46), frame, used),
        transmit(False, desc(0x10000, 1500, 1 << 30), frame),
        # The PHY: read, write and reset, and its interrupt
        [write(0, 0x00, 0x10),
         *[write(0, 0x34, 0x60820000 | reg << 18) for reg in range(32)],
         write(0, 0x34, 0x50828000), write(0, 0x34, 0x50829200),
         read(0, 0x34), read(0, 0x08)],
    ]


def i2c():
    bus = 1                             # with an EEPROM at address 0x50
    setup = [write(bus, 0x6c, 0), write(bus, 0x00, 0x63),
             write(bus, 0x04, 0x50), write(bus, 0x38, 3),
             write(bus, 0x3c, 4), write(bus, 0x30, 0xffff),
             write(bus, 0x6c, 1)]
    status = [read(bus, 0x70), read(bus, 0x34), read(bus, 0x2c),
              read(bus, 0x74), read(bus, 0x78), read(bus, 0x80)]
    clear = [read(bus, offset) for offset in range(0x40, 0x6c, 4)]

    def commands(*values):
        return [write(bus, 0x10, value) for value in values]

    return [
        *sweep(7, 0x100),
        [*setup, *commands(0, 0x10, 0x55, 0xaa, 0x266), *status, *clear],
        [*setup, *commands(0, 0x10, *[0x100] * 7, 0x300), *status,
         *[read(bus, 0x10)] * 9, *clear],
        [*setup, *commands(0, 0x410, *[0x100] * 40), *status, *clear],
        # No device there, and an abort
        [*setup, write(bus, 0x6c, 0), write(bus, 0x04, 0x21),
         write(bus, 0x6c, 1), *commands(1, 2, 0x203), *status, *clear,
         write(bus, 0x6c, 3)],
    ]


def spi():
    bus, gpio, pads = 1, 7, 8           # SPI0, with a flash
    # The flash's chip select, GPIO 8: function 0, output enabled, pull-up
    select = [write(gpio, 0x44, 0), write(pads, 0x24, 0x08)]
    status = [read(bus, offset) for offset in range(0x20, 0x4c, 4)]

    def transfer(mode, *frames, count=0, bits=8):
        return [*select, write(bus, 0x08, 0),
                write(bus, 0x00, mode << 8 | (bits - 1) << 16),
                write(bus, 0x04, count), write(bus, 0x14, 8),
                write(bus, 0x18, 2), write(bus, 0x1c, 3),
                write(bus, 0x10, 1), write(bus, 0x2c, 0x3f),
                write(bus, 0x08, 1), *[write(bus, 0x60, f) for f in frames]]

    return [
        *sweep(7, 0x100),
        [*transfer(0, 0x9f, 0, 0, 0), *status, *[read(bus, 0x60)] * 5],
        [*transfer(1, 6), *transfer(1, 2, 0, 0, 0, *range(16)), *status],
        [*transfer(3, 3, 0, 0, 0, count=70), *status, STEP,
         *[read(bus, 0x60)] * 72, *status],
        [*transfer(2, 0, count=20, bits=16), *[read(bus, 0x60)] * 22,
         *status],
        [*transfer(0, *[0xffffffff] * 70, bits=32), *status],
    ]


def sdio():
    # The second host, after both clock generators: it has an eMMC, whose
    # address the host chooses, where an SD card's is a random number
    host = 3
    rca = 1 << 16

    def command(index, argument=0, response=2, mode=0):
        return [write(host, 0x08, argument),
                write(host, 0x0c, mode, 2),
                write(host, 0x0e, index << 8 | response, 2),
                read(host, 0x10), read(host, 0x30)]

    def data(index, blocks, mode, dma=0):
        return [write(host, 0x28, dma << 3, 1),
                write(host, 0x04, 512 | 7 << 12, 2),
                write(host, 0x06, blocks, 2),
                *command(index, 0, 0x3a, mode)]

    setup = [write(host, 0x29, 0x0f, 1), write(host, 0x2c, 0x07, 2),
             write(host, 0x34, 0xffffffff), write(host, 0x38, 0xffffffff),
             *command(0, 0, 0), *command(1, 0x40300000),
             *command(2, 0, 1), *command(3, rca), *command(7, rca, 3)]
    port = [read(host, 0x20)] * 8
    table = [write(host, 0x58, 0x20000), write(host, 0x5c, RAM >> 32)]

    def descriptor(attributes, length=0, address=0):
        """A 64-bit ADMA2 descriptor, which the host reads in three parts"""
        return (bytes([attributes]), struct.pack("<H", length),
                struct.pack("<Q", RAM + address))

    return [
        *sweep(2, 0x40), *sweep(4, 0x100)[-5:],
        [*setup, *data(17, 1, 0x10), *port, read(host, 0x24)],
        [*setup, *data(24, 1, 0x00), *[write(host, 0x20, 5)] * 8,
         read(host, 0x24)],
        # SDMA, several blocks each way
        [*setup, write(host, 0x00, 0x10000), *data(18, 8, 0x37), STEP,
         read(host, 0x30), write(host, 0x00, 0x11000), *command(12)],
        [*setup, *memory(bytes(range(64))), write(host, 0x00, 0x10e00),
         *data(25, 9, 0x27), write(host, 0x00, 0x11000), STEP],
        # ADMA2 with 64-bit descriptors: a link, a transfer, the end
        [*setup, *table,
         *memory(*descriptor(0x31, 0, 0x30000),
                 *descriptor(0x21, 1024, 0x40000), *descriptor(3)),
         *data(18, 2, 0x33, 3), STEP, read(host, 0x54)],
        [*setup, *table,
         *memory(*descriptor(0x25, 512, 0x40000), bytes(range(256)),
                 *descriptor(0x23, 512, 0x41000)),
         *data(25, 2, 0x23, 3), STEP, read(host, 0x54)],
        # And with 32-bit ones
        [*setup, *table, *memory(words(0x04000023, 0x40000)),
         *data(18, 2, 0x33, 2), STEP, read(host, 0x54)],
        # The SD card as far as its random address
        [write(2, 0x29, 0x0f, 1), write(2, 0x2c, 0x07, 2),
         *[write(2, 0x08, arg) if i % 2 == 0 else write(2, 0x0e, arg, 2)
           for i, arg in enumerate((0, 0, 0x1aa, 0x802, 0, 0x3702,
                                    0x40300000, 0x2902, 0, 0x3702,
                                    0x40300000, 0x2902, 0, 0x201,
                                    0, 0x302, 0, 0x302))], read(2, 0x10)],
        # Stopped at a block gap and resumed
        [*setup, write(host, 0x2a, 1, 1), *data(18, 4, 0x32), *port,
         write(host, 0x2a, 2, 1), write(host, 0x2f, 6, 1)],
    ]


def uart():
    port = 1                            # UART0, after UART10
    return [
        *sweep(7, 0x50),
        # Looped back, with interrupts, through a break and a full FIFO
        [write(port, 0x24, 27), write(port, 0x28, 8),
         write(port, 0x2c, 0x70), write(port, 0x34, 0x12),
         write(port, 0x38, 0x7ff), write(port, 0x30, 0x381),
         *[write(port, 0x00, i) for i in range(34)],
         write(port, 0x2c, 0x71), read(port, 0x18), read(port, 0x40),
         *[read(port, 0x00)] * 34, read(port, 0x04),
         write(port, 0x44, 0x7ff), write(port, 0x30, 0x7f81)],
    ]


def usb():
    # Regions of a controller: capabilities, operational registers, three
    # ports, runtime registers, doorbells and the DWC3's own
    count = 8

    def trb(kind, parameter=0, status=0, flags=0, slot=1):
        return struct.pack("<QII", parameter, status,
                           kind << 10 | flags | slot << 24 | 1)

    end = bytes(16)

    def start(controller, port):
        base = count * controller
        oper, runtime = base + 1, base + 5
        return [
            write(oper, 0x38, 8), write(oper, 0x30, RAM + 0x1000, 8),
            write(oper, 0x18, RAM + 0x2001, 8),
            write(runtime, 0x28, 1), write(runtime, 0x34, RAM >> 32),
            *memory(words(0x3000, RAM >> 32, 64, 0)),
            write(runtime, 0x30, 0x4000),
            write(runtime, 0x38, RAM + 0x3000, 8), write(runtime, 0x20, 2),
            write(oper, 0x00, 5), read(base + 1 + port, 0x00),
            write(base + 1 + port, 0x00, 0x210)]

    def commands(controller, *patterns):
        return [*memory(*patterns, end),
                write(count * controller + 6, 0x00, 0)]

    def ring(controller, endpoint, *patterns):
        # The endpoint's context comes first, for its state
        return [*memory(words(1, 64 << 16 | 4 << 3, 0x7001, 0x10, 8),
                        *patterns, end),
                write(count * controller + 6, 0x04, endpoint)]

    def slot(port, speed):
        """Enable slot 1 and address the device at @port in it"""
        return (trb(9, slot=0), trb(11, RAM + 0x5000), words(0x6000, 0x10),
                words(0, 3), words(1 << 27 | speed << 20, port << 16, 0, 0),
                words(0, 64 << 16 | 4 << 3, 0x7001, 0x10, 8))

    def endpoint(index, kind, size, port, speed):
        """Configure the endpoint of context @index"""
        return (trb(12, RAM + 0x5000), words(0, 1 | 1 << index),
                words(index << 27 | speed << 20, port << 16, 0, 0),
                words(index << 27 | speed << 20, port << 16, 0, 2 << 27),
                words(0, size << 16 | kind << 3 | 3 << 1, 0x8001, 0x10, 8))

    def control(setup, length, incoming):
        return (trb(2, setup, 8, 1 << 6 | 3 << 16, 0),
                trb(3, RAM + 0x9000, length, incoming << 16, 0),
                trb(4, 0, 0, 1 << 5, 0))

    descriptor = control(0x0012000001000680, 18, 1)
    configure = (trb(2, 0x0000000000010900, 8, 1 << 6, 0),
                 trb(4, 0, 0, 1 << 5 | 1 << 16, 0))
    # A SCSI INQUIRY for the drive, in a command block wrapper
    inquiry = (words(0x43425355, 1, 36)
               + b"\x80\0\x06\x12\0\0\0\x24".ljust(19, b"\0"))
    seeds = []
    # The keyboard is on the first controller's first USB 2.0 port (the
    # second port), the drive on the USB 3.0 one of the second controller
    for controller, port, speed in ((0, 2, 3), (1, 1, 4), (0, 2, 1),
                                    (1, 2, 3)):
        setup = [*start(controller, port),
                 *commands(controller, *slot(port, speed))]
        seeds += [
            setup,
            [*setup, *ring(controller, 1, *descriptor),
             *ring(controller, 1, *configure)],
            [*setup, *ring(controller, 1, *configure),
             *commands(controller, *endpoint(3, 7, 8, port, speed)),
             *ring(controller, 3, trb(1, RAM + 0xa000, 8, 1 << 5, 0)),
             STEP, STEP],
            [*setup, *ring(controller, 1, *configure),
             *commands(controller, *endpoint(4, 2, 512, port, speed)),
             *ring(controller, 4, trb(1, RAM + 0xa000, 31, 1 << 5, 0),
                   inquiry),
             *commands(controller, *endpoint(3, 6, 512, port, speed)),
             *ring(controller, 3, trb(1, RAM + 0xb000, 36, 1 << 5, 0)),
             STEP],
            # Evaluate, reset, stop, dequeue, reset the device, disable
            [*setup,
             *(op for kind in (13, 14, 15, 16, 17, 10, 23)
               for op in commands(controller,
                                  trb(kind, RAM + 0x5000,
                                      flags=1 << 16)))],
        ]
    sweeps = sweep(2 * count, 0x40) + sweep(2 * count, 0x40, (0x100,))
    return sweeps + seeds


TARGETS = {"rp1": rp1, "rp1-ethernet": ethernet, "rp1-i2c": i2c,
           "rp1-sdio": sdio, "rp1-spi": spi, "rp1-uart": uart,
           "rp1-usb": usb}


def main():
    target, directory = sys.argv[1:]
    for i, ops in enumerate(TARGETS[target]()):
        data = SEPARATOR.join(ops)
        if len(data) > MAX_LEN:
            sys.exit(f"seeds.py: {target}'s input {i} has {len(data)} bytes")
        Path(directory, f"seed-{i:02}").write_bytes(data)


if __name__ == "__main__":
    main()
