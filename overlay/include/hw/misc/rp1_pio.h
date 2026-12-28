/*
 * Raspberry Pi RP1 programmable I/O
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_RP1_PIO_H
#define HW_MISC_RP1_PIO_H

#include "hw/core/sysbus.h"
#include "hw/gpio/rp1_gpio.h"
#include "qemu/timer.h"
#include "qom/object.h"

#define TYPE_RP1_PIO "rp1-pio"
OBJECT_DECLARE_SIMPLE_TYPE(RP1PIOState, RP1_PIO)

#define RP1_PIO_NUM_SMS         4
#define RP1_PIO_NUM_INSTRS      32
#define RP1_PIO_NUM_PINS        28
#define RP1_PIO_NUM_IRQS        2
#define RP1_PIO_FIFO_DEPTH      8           /* twice that when joined */
#define RP1_PIO_GPIO_FUNC       7
#define RP1_PIO_MMIO_SIZE       0x4000
#define RP1_PIO_INPUT_QUEUE     8

typedef struct RP1PIOFifo {
    uint32_t data[2 * RP1_PIO_FIFO_DEPTH];
    uint32_t first;
    uint32_t count;
} RP1PIOFifo;

typedef struct RP1PIOStateMachine {
    /* Registers */
    uint32_t clkdiv;
    uint32_t execctrl;
    uint32_t shiftctrl;
    uint32_t pinctrl;
    uint32_t dmactrl[2];
    uint32_t pc;
    RP1PIOFifo tx;
    RP1PIOFifo rx;
    bool enabled;

    uint32_t x;
    uint32_t y;
    uint32_t isr;
    uint32_t osr;
    uint32_t isr_count;         /* bits shifted in, and out: 32 is empty */
    uint32_t osr_count;

    /*
     * The clock enables, in 256ths of a cycle of the PIO's clock: one that
     * the others are counted from, and the one of the next instruction
     */
    uint64_t phase;
    uint64_t next;

    uint32_t forced_instr;      /* what runs instead of the one at pc */
    bool forced;
    bool stalled;               /* this instruction has begun, not ended */
    bool blocked;               /* only a change of something ends the stall */
    bool irq_wait;              /* its IRQ WAIT has set the flag */
} RP1PIOStateMachine;

/*
 * MMIO region 0: the window the host has to the FIFOs.
 * Interrupt outputs: the block's two interrupts.
 * Properties:
 *  "gpio": the pins, an rp1-gpio.
 *  "clock-error-ppt": how far off its 200 MHz the clock is, parts in 10^12.
 *  "quantum": how long, in nanoseconds, programs run at a time. An edge can
 *      get this late to the rest of the machine, but with the time it has.
 *  "shortcuts": whether loops and stalls that change nothing are run at once,
 *      which tells in nothing but the speed: "off" is there to test that.
 *
 * The registers of the block itself are on the bus of the RP1's processors,
 * whose firmware the host asks to use them: rp1_firmware.c does it through
 * rp1_pio_read() and rp1_pio_write(), with their offsets.
 */
struct RP1PIOState {
    /*< private >*/
    SysBusDevice parent_obj;

    /*< public >*/
    MemoryRegion iomem;
    qemu_irq irq[RP1_PIO_NUM_IRQS];
    qemu_irq pin[RP1_PIO_NUM_PINS];

    RP1GpioState *gpio;
    int64_t clock_error_ppt;
    uint32_t quantum;
    bool shortcuts;

    Notifier input_notifier;
    QEMUTimer *timer;
    bool running;

    RP1PIOStateMachine sm[RP1_PIO_NUM_SMS];
    uint32_t instr[RP1_PIO_NUM_INSTRS];
    uint32_t fdebug;
    uint32_t flags;             /* the IRQ register */
    uint32_t flags_before;      /* as they were as the cycle began */
    uint32_t flags_set;         /* those a program has set in the cycle */
    uint32_t inte[RP1_PIO_NUM_IRQS];
    uint32_t intf[RP1_PIO_NUM_IRQS];

    uint32_t out;               /* the level and direction latches */
    uint32_t oe;
    uint32_t pins_out;          /* what the pins were last told */
    uint32_t pins_oe;

    uint64_t cycle;             /* how far the programs have run */
    uint32_t input;             /* the pins, past the synchronisers */
    uint32_t pads;              /* before them */
    uint64_t queue_cycle[RP1_PIO_INPUT_QUEUE];  /* on their way through */
    uint32_t queue_input[RP1_PIO_INPUT_QUEUE];
    uint32_t queue_len;
};

uint32_t rp1_pio_read(RP1PIOState *s, uint32_t offset);
void rp1_pio_write(RP1PIOState *s, uint32_t offset, uint32_t value);

/* The block's registers: Raspberry Pi's proc_pio.h, in its piolib */
#define RP1_PIO_CTRL            0x000
#define  RP1_PIO_CTRL_ENABLE(n)         BIT(n)
#define  RP1_PIO_CTRL_RESTART(n)        BIT(4 + (n))
#define  RP1_PIO_CTRL_CLKDIV_RESTART(n) BIT(8 + (n))
#define RP1_PIO_FSTAT           0x004
#define  RP1_PIO_FSTAT_RXFULL(n)        BIT(n)
#define  RP1_PIO_FSTAT_RXEMPTY(n)       BIT(8 + (n))
#define  RP1_PIO_FSTAT_TXFULL(n)        BIT(16 + (n))
#define  RP1_PIO_FSTAT_TXEMPTY(n)       BIT(24 + (n))
#define RP1_PIO_FDEBUG          0x008
#define  RP1_PIO_FDEBUG_RXSTALL(n)      BIT(n)
#define  RP1_PIO_FDEBUG_RXUNDER(n)      BIT(8 + (n))
#define  RP1_PIO_FDEBUG_TXOVER(n)       BIT(16 + (n))
#define  RP1_PIO_FDEBUG_TXSTALL(n)      BIT(24 + (n))
#define RP1_PIO_FLEVEL          0x00c       /* low 4 bits of each level */
#define RP1_PIO_FLEVEL2         0x010       /* and their fifth */
#define RP1_PIO_TXF(n)          (0x014 + (n) * 4)
#define RP1_PIO_RXF(n)          (0x024 + (n) * 4)
#define RP1_PIO_IRQ             0x034
#define RP1_PIO_IRQ_FORCE       0x038
#define RP1_PIO_SYNC_BYPASS     0x03c
#define RP1_PIO_DBG_PADOUT      0x040
#define RP1_PIO_DBG_PADOE       0x044
#define RP1_PIO_DBG_CFGINFO     0x048
#define RP1_PIO_INSTR_MEM(n)    (0x04c + (n) * 4)
#define RP1_PIO_SM(n)           (0x0cc + (n) * 0x20)
#define  RP1_PIO_SM_CLKDIV      0x00
#define  RP1_PIO_SM_EXECCTRL    0x04
#define  RP1_PIO_SM_SHIFTCTRL   0x08
#define   RP1_PIO_AUTOPUSH              BIT(16)
#define   RP1_PIO_AUTOPULL              BIT(17)
#define   RP1_PIO_FJOIN_TX              BIT(30)
#define   RP1_PIO_FJOIN_RX              BIT(31)
#define  RP1_PIO_SM_ADDR        0x0c
#define  RP1_PIO_SM_INSTR       0x10
#define  RP1_PIO_SM_PINCTRL     0x14
#define  RP1_PIO_SM_DMACTRL_TX  0x18
#define  RP1_PIO_SM_DMACTRL_RX  0x1c
#define RP1_PIO_INTR            0x14c
#define RP1_PIO_INTE(n)         (0x150 + (n) * 12)
#define RP1_PIO_INTF(n)         (0x154 + (n) * 12)
#define RP1_PIO_INTS(n)         (0x158 + (n) * 12)

#endif /* HW_MISC_RP1_PIO_H */
