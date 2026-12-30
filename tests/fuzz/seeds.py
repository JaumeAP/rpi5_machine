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
    for region in regions:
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
        *sweep(range(10), 0x80), *sweep(range(10), 0x40, (0x2000, 0x3000)),
        *sweep(range(10), 0x40, (0x4000, 0x8000)),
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


def dma():
    # SPI1, and I2S1, which a codec clocks: I2S0's own clock is off here
    spi, i2s, dmac = 2, 8, 10
    # What the peripherals' registers are on the RP1's bus
    spi_data, i2s_out, i2s_in = 0x40054060, 0x400a41c8, 0x400a41c0
    bus = 0xc0 << 32
    valid, last, notify = 1 << 63, 1 << 62, 1 << 58
    to_peripheral, from_peripheral = 1 << 32, 2 << 32
    keep_source, keep_destination = 1 << 4, 1 << 6

    def item(source, destination, count, control):
        return struct.pack("<QQQQQ", source, destination, count - 1,
                           RAM + 0x10000, control | valid) + bytes(24)

    def start(channel, *items, config=0):
        base = 0x100 * (channel + 1)
        config |= 15
        return [*memory(*items), write(dmac, 0x10, 3),
                write(dmac, base + 0x20, config),
                write(dmac, base + 0x24, config >> 32),
                write(dmac, base + 0x28, 0x10000),
                write(dmac, base + 0x2c, RAM >> 32),
                write(dmac, 0x18, 0x101 << channel)]

    def status(channel):
        base = 0x100 * (channel + 1)
        return [read(dmac, offset) for offset in
                (0x18, 0x30, *range(base, base + 0xa0, 4))]

    loop = [write(spi, 0x00, 7 << 16 | 1 << 11), write(spi, 0x14, 20),
            write(spi, 0x50, 32), write(spi, 0x54, 7), write(spi, 0x4c, 3),
            write(spi, 0x08, 1), write(spi, 0x10, 1)]
    play = [write(i2s, 0x34, 2), write(i2s, 0x4c, 11), write(i2s, 0x00, 1),
            write(i2s, 0x08, 1), write(i2s, 0x200, 1 << 17)]
    record = [write(i2s, 0x48, 3), write(i2s, 0x00, 1),
              write(i2s, 0x04, 1), write(i2s, 0x200, 1 << 16)]
    return [
        *sweep(range(11), 0x80), *sweep(range(7, 11), 0x100, (0x100,)),
        # Memory to memory: one block, and a list with several widths
        [write(dmac, 0x10, 3), write(dmac, 0x104, RAM >> 32),
         write(dmac, 0x10c, RAM >> 32), write(dmac, 0x100, 0x20000),
         write(dmac, 0x108, 0x30000), write(dmac, 0x110, 63),
         write(dmac, 0x118, 4 << 8 | 2 << 11), write(dmac, 0x18, 0x101),
         STEP, *status(0), write(dmac, 0x198, 0xffffffff)],
        [*start(3, item(RAM + 0x20000, RAM + 0x30000, 13, notify | 3 << 11),
                item(RAM + 0x20000, RAM + 0x40000, 9, last | 3 << 8)),
         STEP, STEP, *status(3)],
        # Suspended, resumed and aborted
        [*start(1, item(RAM + 0x20000, RAM + 0x30000, 1 << 20, 0)),
         write(dmac, 0x18, 0x2020000), STEP, write(dmac, 0x18, 0x2000000),
         STEP, write(dmac, 0x248, 1), write(dmac, 0x1c, 0x202), *status(1)],
        # Both ways through an SPI controller's loop
        [*start(0, item(bus | spi_data, RAM + 0x30000, 100,
                        last | keep_source | 2 << 14),
                config=from_peripheral | 0x0e << 4),
         *start(1, item(RAM + 0x20000, bus | spi_data, 100,
                        last | keep_destination | 2 << 18),
                config=to_peripheral | 0x0f << 11),
         STEP, *loop, STEP, STEP, STEP, *status(0), *status(1)],
        # Sound out and in
        [*start(2, item(RAM + 0x20000, bus | i2s_out, 200,
                        last | keep_destination | 1 << 8 | 1 << 11 | 1 << 18),
                config=to_peripheral | 0x22 << 11),
         *play, STEP, STEP, *status(2), read(i2s, 0x38), write(i2s, 0, 0)],
        [*start(4, item(bus | i2s_in, RAM + 0x30000, 200,
                        last | keep_source | 2 << 8 | 2 << 11 | 1 << 14),
                config=from_peripheral | 0x21 << 4),
         *record, *[STEP] * 5, *status(4), read(i2s, 0x38),
         read(i2s, 0x20), read(i2s, 0x24), read(i2s, 0x40)],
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
        *sweep(range(1), 0x800),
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
        *sweep(range(7), 0x100),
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
        *sweep(range(7), 0x100),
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
        *sweep(range(2), 0x40), *sweep(range(4), 0x100)[-5:],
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
        *sweep(range(7), 0x50),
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
    sweeps = [*sweep(range(2 * count), 0x40),
              *sweep(range(2 * count), 0x40, (0x100,))]
    return sweeps + seeds


def soc():
    """The BCM2712's devices, by the order of their addresses"""
    systimer, watchdog, rng, ddc = 10, 12, 13, 16
    gpio, serial, avs, gic, gic_cpu = 20, 21, 27, 28, 29
    password = 0x5a000000
    return [
        *sweep(range(36), 0x60),
        # The watchdog: to a full reset, and started again
        [write(watchdog, 0x24, password | 16),
         write(watchdog, 0x1c, password | 0x20), STEP,
         read(watchdog, 0x24), write(watchdog, 0x24, password | 0xfffff),
         write(watchdog, 0x20, password | 0x555), read(watchdog, 0x1c)],
        # The system timer's comparators
        [*[write(systimer, 0x0c + 4 * n, 0x100 << n) for n in range(4)],
         STEP, STEP, read(systimer, 0x00), write(systimer, 0x00, 0xf),
         read(systimer, 0x04), read(systimer, 0x08)],
        # Random numbers as they come, with an interrupt
        [write(rng, 0x00, 1), write(rng, 0x10, 0x40000),
         write(rng, 0x1c, 0x20001), write(rng, 0x24, 0x400), STEP,
         *[read(rng, 0x20)] * 20, read(rng, 0x18), read(rng, 0x24),
         write(rng, 0x04, 1), write(rng, 0x04, 0)],
        # The display's EDID: its address, then 32 bytes with a restart
        [write(ddc, 0x50, 0x40), write(ddc, 0x00, 0xa0),
         write(ddc, 0x04, 0), write(ddc, 0x24, 1), write(ddc, 0x28, 0x40),
         write(ddc, 0x2c, 0x11), read(ddc, 0x2c), write(ddc, 0x2c, 0),
         write(ddc, 0x00, 0xa1), write(ddc, 0x24, 32),
         write(ddc, 0x28, 0x41), write(ddc, 0x2c, 0x01),
         *[read(ddc, 0x30 + 4 * n) for n in range(8)], write(ddc, 0x2c, 0)],
        # Lines out, and interrupts by edge and level
        [write(gpio, 0x08, 0), write(gpio, 0x04, 0xffffffff),
         write(gpio, 0x08, 0xffff0000), write(gpio, 0x10, 0xffff0000),
         write(gpio, 0x0c, 0xff000000), write(gpio, 0x18, 0x00ff0000),
         write(gpio, 0x14, 0xffffffff), read(gpio, 0x1c),
         write(gpio, 0x1c, 0xffffffff)],
        # The Bluetooth's UART, looped back
        [write(serial, 0x0c, 0x83), write(serial, 0x00, 1),
         write(serial, 0x0c, 0x03), write(serial, 0x08, 0x07),
         write(serial, 0x10, 0x10), write(serial, 0x04, 0x0f),
         *[write(serial, 0x00, i) for i in range(20)], STEP,
         *[read(serial, 0x00)] * 20, read(serial, 0x08),
         read(serial, 0x14), read(serial, 0x18)],
        [read(avs, offset) for offset in range(0, 0x300, 4)],
        # Interrupts of every kind: enabled, raised, taken and ended
        [write(gic, 0x000, 1), write(gic_cpu, 0x00, 1),
         write(gic_cpu, 0x04, 0xf0),
         *[write(gic, 0x100 + 4 * n, 0xffffffff) for n in range(10)],
         *[write(gic, 0x820 + 4 * n, 0x01010101) for n in range(4)],
         write(gic, 0xf00, 0x02000001), write(gic, 0x204, 0xffffffff),
         *[op for _ in range(4) for op in
           (read(gic_cpu, 0x0c), write(gic_cpu, 0x10, 33))],
         write(gic, 0x384, 0xffffffff), read(gic_cpu, 0x18)],
        *[[op for offset in range(base, base + 0x100, 4)
           for op in (write(gic, offset, 0xa5a5a5a5), read(gic, offset))]
          for base in (0x000, 0x100, 0x200, 0x300, 0x400, 0x800, 0xc00,
                       0xf00)],
    ]


def mbox():
    """The firmware's property interface, tag by tag, as the device reads
    the messages: a word at a time"""
    buffer = 0xc0000000 | 0x10000       # The VideoCore's view of the memory

    def message(tag, *values, size=None):
        size = 4 * len(values) if size is None else size
        return [*memory(*[words(w) for w in (24 + size, tag, size, *values,
                                             0)]),
                write(0, 0x20, buffer | 8), read(0, 0x00)]

    one_id = [0x00020001, 0x00020002, 0x00030001, 0x00030002, 0x00030003,
              0x00030004, 0x00030005, 0x00030006, 0x00030007, 0x00030008,
              0x00030009, 0x0003000a, 0x0003000b, 0x0003000d, 0x0003000e,
              0x0003000f, 0x00030014, 0x00030021, 0x00030030, 0x00030041,
              0x00030043, 0x00030046, 0x00030047, 0x00030048, 0x00030064,
              0x00030066, 0x00030081, 0x00030087, 0x00040016, 0x00040018]
    none = [*range(0x00000001, 0x00000004), *range(0x00010001, 0x00010008),
            *range(0x00040003, 0x00040015), 0x00050001, 0x00060001]
    setting = [0x00028001, 0x00038001, 0x00038002, 0x00038003, 0x00038004,
               0x00038007, 0x00038009, 0x00038021, 0x00038030, 0x00038041,
               0x00038043, 0x00038064, 0x00038081, 0x00038087]
    frame = [(0x00048003, 640, 480), (0x00048004, 640, 960), (0x00048005, 16),
             (0x00048006, 1), (0x00048007, 2), (0x00048009, 0, 480),
             (0x0004800a, 1, 2, 3, 4), (0x00048008, 1280),
             (0x00040001, 4096, 0), (0x00040002, 1), (0x00040008, 0),
             (0x0004800b, 0, 8, *range(8)), (0x00048001,)]
    messages = [
        *[message(tag, *[0] * 8) for tag in none],
        *[message(tag, 3, 0, 0, 0) for tag in one_id],
        *[message(tag, 3, 1, 1) for tag in setting],
        *[message(*tag) for tag in frame],
    ]
    # vcgencmd's commands, whose text the device reads at once
    texts = (b"measure_temp", b"measure_clock arm", b"measure_volts core",
             b"get_config int", b"version", b"get_mem arm", b"commands",
             b"x" * 100)
    messages += [
        [*memory(words(24 + 260), words(0x00030080), words(256),
                 bytes(4) + text + bytes(4), text + bytes(252 - len(text)),
                 words(0)),
         write(0, 0x20, buffer | 8), read(0, 0x00)] for text in texts]
    return [
        *sweep(range(1), 0x100),
        *[[op for ops in messages[i:i + 16] for op in ops]
          for i in range(0, len(messages), 16)],
        # The framebuffer's own channel, and more than the queue holds
        [*memory(*[words(w) for w in (800, 600, 800, 1200, 32, 0, 600)]),
         write(0, 0x20, buffer | 1), read(0, 0x18), read(0, 0x00)],
        [write(0, 0x1c, 1), *[write(0, 0x20, buffer | 8)] * 20,
         read(0, 0x18), *[read(0, 0x00)] * 20],
    ]


def sdhci():
    # A card's address is random here: rp1-sdio's inputs transfer data
    return [*sweep(range(4), 0x100), *sweep(range(4), 0x40, (0x100,))]


def pcie():
    # Each root complex is in three parts, around its interrupt controllers;
    # the drive is behind the second, and the memory at its PCI address RAM
    parts = 3
    first, last = parts, 2 * parts - 1
    window = 0x1b80000000

    def rc(offset, value):
        if offset >= 0x4518:
            return write(last, offset - 0x4518, value)
        return write(first, offset, value)

    def drive(offset, value):
        return rc(0x8000 + offset, value)

    link = [rc(0x4064, 4), rc(0x18, 0x010100), rc(0x20, 0x80008000),
            rc(0x04, 6), rc(0x9000, 1 << 20)]
    windows = [
        rc(0x400c, 0x80000000), rc(0x4010, 0),
        rc(0x4070, (window + 0x7fffffff >> 20 & 0xfff) << 20
           | (window >> 20 & 0xfff) << 4),
        rc(0x4080, window >> 32), rc(0x4084, window + 0x7fffffff >> 32),
        rc(0x402c, 21), rc(0x4030, RAM >> 32), rc(0x40ac, 1), rc(0x40b0, 0)]
    setup = [*link, *windows, drive(0x10, 0x80000000), drive(0x14, 0),
             drive(0x04, 6)]
    nvme = 3 * parts                    # Once the window maps it

    def nvme_command(opcode, *dwords, namespace=0):
        return struct.pack("<IIQQQQ", 7 << 16 | opcode, namespace, 0, 0,
                           RAM + 0x40000, RAM + 0x41000) + words(
                               *dwords, *[0] * (6 - len(dwords)))

    return [
        *[ops for base in range(0, 0x4400, 0x400)
          for ops in sweep(range(1), 0x40, (base,))],
        *sweep(range(3 * parts), 0x40),
        *sweep(range(3 * parts), 0x140, (0x4000,)),
        # Configuration space, through the window onto it
        [*link, *[read(last, 0x8000 - 0x4518 + offset)
                  for offset in range(0, 0x100, 4)],
         drive(0x04, 0x406), drive(0x10, 0xffffffff),
         rc(0x9000, 0), rc(0x9000, 0xffffffff), rc(0x9210, 2), rc(0x9210, 0)],
        # The message-signalled interrupts, and PERST# with a window up
        [*setup, rc(0x4044, 0xfffffffd), rc(0x4048, 0), rc(0x404c, 0xffe06540),
         rc(0x4064, 0), rc(0x4064, 5), rc(0x4304, 1 << 27)],
        # The drive's administration queue, with commands from the memory
        [*setup, write(nvme, 0x24, 0x000f000f),
         write(nvme, 0x28, 0x10000), write(nvme, 0x2c, RAM >> 32),
         write(nvme, 0x30, 0x20000), write(nvme, 0x34, RAM >> 32),
         write(nvme, 0x14, 0x00460001), read(nvme, 0x1c),
         *memory(nvme_command(6, 1), nvme_command(9, 7, 0x10001),
                 nvme_command(2, 0x007f0002)),
         write(nvme, 0x1000, 3), STEP, STEP, write(nvme, 0x1004, 3)],
    ]


TARGETS = {"mbox": mbox, "pcie": pcie, "rp1": rp1, "rp1-dma": dma,
           "rp1-ethernet": ethernet,
           "rp1-i2c": i2c, "rp1-sdio": sdio, "rp1-spi": spi,
           "rp1-uart": uart, "rp1-usb": usb, "sdhci": sdhci, "soc": soc}


def main():
    target, directory = sys.argv[1:]
    for i, ops in enumerate(TARGETS[target]()):
        data = SEPARATOR.join(ops)
        if len(data) > MAX_LEN:
            sys.exit(f"seeds.py: {target}'s input {i} has {len(data)} bytes")
        Path(directory, f"seed-{i:02}").write_bytes(data)


if __name__ == "__main__":
    main()
