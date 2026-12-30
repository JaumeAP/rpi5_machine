#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Write rp1_regfile.h, the registers without a function, from extract.py's
JSON of the RP1 peripherals datasheet.

    gen_header.py RP1.json > overlay/include/hw/misc/rp1_regfile.h
"""

import json
import sys

from stress import masks, offsets

# block, C name, offsets that rp1.c models by hand
BLOCKS = [("TICKS", "ticks", ()), ("DMA_TICK", "dma_tick", ()),
          ("ETH_CFG", "eth_cfg", ()),
          ("PCIE_CFG", "pcie_ext", range(0x004, 0x110))]


def main(path):
    regs = json.load(open(path))
    print("""/*
 * RP1 registers that are only storage: their writable bits and their values
 * after a reset, from the RP1 peripherals datasheet (build 2023-11-07).
 * Written by tests/regstress/gen_header.py: do not edit.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_RP1_REGFILE_H
#define HW_MISC_RP1_REGFILE_H

typedef struct RP1Reg {
    uint16_t offset;
    uint32_t wmask;
    uint32_t reset;
} RP1Reg;""")
    for block, name, skip in BLOCKS:
        table = {}
        for reg in regs:
            if reg["block"] != block:
                continue
            rw, _, _, reset = masks(reg["fields"])
            for off in offsets(reg["offsets"]):
                if off not in skip:
                    table[off] = (rw, reset)
        print(f"\nstatic const RP1Reg rp1_{name}_regs[] = {{")
        for off, (rw, reset) in sorted(table.items()):
            print(f"    {{ 0x{off:03x}, 0x{rw:08x}, 0x{reset:08x} }},")
        print("};")
        print(f"#define RP1_NUM_{name.upper()}_REGS {len(table)}")
    print("\n#endif")


if __name__ == "__main__":
    main(*sys.argv[1:])
