/*
 * Synopsys DesignWare I2S controller (DW_apb_i2s)
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_AUDIO_DESIGNWARE_I2S_H
#define HW_AUDIO_DESIGNWARE_I2S_H

#include "hw/core/sysbus.h"
#include "hw/dma/dw_dma_req.h"
#include "qemu/audio.h"
#include "qemu/fifo32.h"
#include "qemu/fifo8.h"
#include "qemu/timer.h"
#include "qom/object.h"

#define TYPE_DESIGNWARE_I2S "designware-i2s"
OBJECT_DECLARE_SIMPLE_TYPE(DesignWareI2SState, DESIGNWARE_I2S)

#define DESIGNWARE_I2S_MAX_CHANNELS 4

/* A channel: a data line each way, with a left and a right sample a frame */
typedef struct DesignWareI2SChannel {
    Fifo32 tx[2];
    Fifo32 rx[2];
    uint32_t rer;
    uint32_t ter;
    uint32_t rcr;
    uint32_t tcr;
    uint32_t imr;
    uint32_t overruns;          /* ISR's bits that reads of ROR and TOR clear */
    uint32_t rfcr;
    uint32_t tfcr;

    uint32_t tx_due;            /* frames late for the data that tx lacks */

    /* The rest is not migrated */
    DesignWareI2SState *i2s;
    SWVoiceOut *out;
    SWVoiceIn *in;
    uint32_t out_rate;          /* what the voices were last opened for */
    uint32_t in_rate;
    Fifo8 playing;              /* sent, and not yet taken by the backend */
    Fifo8 recorded;             /* received, late for the room that rx lacks */
} DesignWareI2SChannel;

/*
 * An I2S controller, whose data lines are QEMU's audio: it plays what the
 * channels send, and they receive what it records.
 *
 * MMIO region 0: the registers.
 * Interrupt output: the combined one.
 * Clock input "i2sclk": the bit clock, of a producer.
 * Named GPIO outputs "dma-tx" and "dma-rx": the requests to a DMA controller,
 * for a burst and for a single item (DW_DMA_REQ_*).
 * Properties: "audiodev"; the choices made where the IP is synthesized,
 * "channels" (1 to 4), "fifo-depth" (2, 4, 8 or 16) and "producer", whether
 * it makes the bit and word clocks; and "sample-rate", the word clock that
 * the codec gives a consumer, in Hz.
 */
struct DesignWareI2SState {
    /*< private >*/
    SysBusDevice parent_obj;

    /*< public >*/
    MemoryRegion mmio;
    qemu_irq irq;
    qemu_irq dma_tx[DW_DMA_NUM_REQ_LINES];
    qemu_irq dma_rx[DW_DMA_NUM_REQ_LINES];
    Clock *i2sclk;
    QEMUTimer timer;
    AudioBackend *audio_be;

    uint8_t num_channels;
    uint8_t fifo_depth;
    bool producer;
    uint32_t sample_rate;

    uint32_t ier;
    uint32_t irer;
    uint32_t iter;
    uint32_t cer;
    uint32_t ccr;
    uint32_t dmacr;
    /* The next sample's place in RXDMA's and TXDMA's round of the channels */
    uint32_t rxdma_pos;
    uint32_t txdma_pos;
    DesignWareI2SChannel ch[DESIGNWARE_I2S_MAX_CHANNELS];

    uint32_t rate;              /* frames a second now, 0 when stopped */
    int64_t start_ns;           /* when frame 0 was, and how many have been */
    uint64_t frames;
};

#endif /* HW_AUDIO_DESIGNWARE_I2S_H */
