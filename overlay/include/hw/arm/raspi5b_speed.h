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
 * From now on, let every vCPU run only the share of the time in which it does
 * a Pi 5 core's work, on a host whose cores are @ratio times as fast; 0 has
 * this host's timed on a fixed load. Returns the ratio, or 0 if nothing is
 * held: the host is no faster, or not a Mac. The vCPUs must exist. For the hvf
 * accelerator.
 */
double raspi5b_speed_start(double ratio);

/*
 * The highest ratio: raspi5b_speed.c's waits, 5 ms of every 6 or so, cannot
 * hold a core below about a sixth of its speed
 */
#define RASPI5B_SPEED_RATIO_MAX         5

#endif /* HW_ARM_RASPI5B_SPEED_H */
