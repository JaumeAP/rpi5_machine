/*
 * Raspberry Pi RP1 in a device tree
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_RP1_FDT_H
#define HW_MISC_RP1_FDT_H

/*
 * Add the RP1 to the device tree @fdt, under the node of its PCI root
 * complex, @pcie. Every peripheral that needs something of the board is
 * disabled.
 */
void rp1_fdt_populate(void *fdt, const char *pcie);

/*
 * The path of the node that has @name, such as "ethernet@40100000", on the
 * bus rp1_fdt_populate() made under @pcie; to be freed. The GPIO block,
 * "pinctrl@400d0000", and the clocks, "clocks@40018000", have phandles.
 */
char *rp1_fdt_node_path(const char *pcie, const char *name);

/*
 * The path of the node of the peripheral at @offset in BAR1, of @type such
 * as "serial" or "ethernet", as rp1_fdt_populate() names it; to be freed
 */
char *rp1_fdt_peripheral_path(const char *pcie, const char *type,
                              uint32_t offset);

#endif /* HW_MISC_RP1_FDT_H */
