/*
 * Raspberry Pi 5 Model B: hold a faster host's cores to a Pi 5's speed
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_RASPI5B_SPEED_H
#define HW_ARM_RASPI5B_SPEED_H

/*
 * Time this host's core on a fixed load, and from then on let every vCPU run
 * only the share of the time in which it does a Pi 5 core's work. The vCPUs
 * must exist. For the hvf accelerator: nothing is done on other hosts.
 */
void raspi5b_speed_start(void);

#endif /* HW_ARM_RASPI5B_SPEED_H */
