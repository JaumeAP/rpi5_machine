/*
 * Cadence GEM: the IEEE 1588 time stamp unit's clock, and which frames a
 * descriptor time stamp mode covers
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_NET_CADENCE_GEM_TSU_H
#define HW_NET_CADENCE_GEM_TSU_H

/* Which frames a descriptor time stamp mode asks for */
#define GEM_TSMODE_DISABLED     0
#define GEM_TSMODE_PTP_EVENT    1
#define GEM_TSMODE_PTP          2
#define GEM_TSMODE_ALL          3

typedef struct CadenceGEMTSU {
    uint32_t clk_hz;
    /* The time at virtual clock @anchor */
    uint64_t sec;
    uint32_t nsec;
    int64_t anchor;
    /* Time added per tick of clk_hz, in nanoseconds with 24 fraction bits */
    uint32_t incr;
} CadenceGEMTSU;

/*
 * The mode that a frame needs: GEM_TSMODE_PTP_EVENT for a PTP event message,
 * GEM_TSMODE_PTP for another PTP message, GEM_TSMODE_ALL for the rest.
 */
unsigned gem_ts_class(const uint8_t *buf, size_t len);

/* Stopped at 0 */
void gem_tsu_reset(CadenceGEMTSU *t);
/* The time now */
void gem_tsu_get(const CadenceGEMTSU *t, uint64_t *sec, uint32_t *nsec);
/* Start counting again from the present time, before changing it or its rate */
void gem_tsu_rebase(CadenceGEMTSU *t);
/* Add or subtract nanoseconds, as a write of @val to the adjust register */
void gem_tsu_adjust(CadenceGEMTSU *t, uint32_t val);

#endif /* HW_NET_CADENCE_GEM_TSU_H */
