/*
 * RP1 atomic register access
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * RP1 peripherals datasheet, section 2.4: most register blocks decode four
 * times, 4 KiB apart. Writes to the aliases XOR, set or clear the bits
 * written; reads return the register, those of the XOR alias without the
 * side effects a read may have.
 */

#ifndef HW_MISC_RP1_ATOMIC_H
#define HW_MISC_RP1_ATOMIC_H

#include "exec/hwaddr.h"
#include "qemu/bitops.h"

typedef enum RP1Atomic {
    RP1_ATOMIC_RW,
    RP1_ATOMIC_XOR,
    RP1_ATOMIC_SET,
    RP1_ATOMIC_CLR,
} RP1Atomic;

#define RP1_ATOMIC_ALIAS_SIZE   0x1000

static inline RP1Atomic rp1_atomic_op(hwaddr offset)
{
    return extract64(offset, 12, 2);
}

static inline hwaddr rp1_atomic_reg(hwaddr offset)
{
    return offset % RP1_ATOMIC_ALIAS_SIZE;
}

/* The value a write of @value gives a register that holds @old */
static inline uint32_t rp1_atomic_apply(RP1Atomic op, uint32_t old,
                                        uint32_t value)
{
    switch (op) {
    case RP1_ATOMIC_XOR:
        return old ^ value;
    case RP1_ATOMIC_SET:
        return old | value;
    case RP1_ATOMIC_CLR:
        return old & ~value;
    default:
        return value;
    }
}

#endif /* HW_MISC_RP1_ATOMIC_H */
