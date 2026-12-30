/*
 * Raspberry Pi RP1 clocks
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Three PLLs, fed by a 50 MHz crystal, and the clock generators that divide
 * them down. The registers keep what software writes and report the PLLs as
 * locked and the clocks as switched at once. Of the clocks, the timing of a
 * modelled device depends only on clk_i2s. The frequency counter does not
 * count.
 *
 * Sources: the datasheet has no more than the blocks' addresses and names
 * Linux's driver as the reference (section 2.5.6), so the registers are
 * those of drivers/clk/clk-rp1.c in raspberrypi/linux rpi-6.18.y. What that
 * leaves open follows the RP2040, whose datasheet (sections 2.15 and 2.18)
 * has the same clock generators and PLLs.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/host-utils.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/registerfields.h"
#include "hw/misc/rp1_atomic.h"
#include "hw/misc/rp1_clocks.h"
#include "migration/vmstate.h"
#include "trace.h"

#define RP1_CLOCKS_BLOCK_SIZE   (4 * RP1_ATOMIC_ALIAS_SIZE)

enum {
    BLOCK_MAIN,
    BLOCK_VIDEO,
    BLOCK_PLL_SYS,
    BLOCK_PLL_AUDIO,
    BLOCK_PLL_VIDEO,
};

/* clocks_main */
REG32(GPCLK_OE_CTRL,            0x000)
#define GPCLK_OE_CTRL_WMASK     0x3f
/* The first and last clock generator, 16 bytes each */
REG32(CLK_SYS_CTRL,             0x014)
REG32(CLK_SLOW_SYS_CTRL,        0x024)
REG32(CLK_UART_CTRL,            0x054)
REG32(CLK_I2S_CTRL,             0x0b4)
REG32(CLK_GP5_SEL,              0x1d0)
REG32(CLK_SYS_RESUS_CTRL,       0x20c)
REG32(CLK_SLOW_SYS_RESUS_CTRL,  0x214)
REG32(FC0_REF_KHZ,              0x21c)
REG32(FC0_SRC,                  0x230)
REG32(FC0_STATUS,               0x234)
REG32(FC0_RESULT,               0x238)

/* A clock generator, in clocks_main or clocks_video */
enum {
    CLK_CTRL,
    CLK_DIV_INT,
    CLK_DIV_FRAC,
    CLK_SEL,
    CLK_NUM_REGS,
};
FIELD(CLK_CTRL, SRC, 0, 2)
FIELD(CLK_CTRL, AUXSRC, 5, 5)
FIELD(CLK_CTRL, ENABLE, 11, 1)
#define CLK_SYS_SRC_PLL_SYS     2
#define CLK_UART_AUXSRC_XOSC    2
enum {
    CLK_I2S_AUXSRC_XOSC,
    CLK_I2S_AUXSRC_PLL_AUDIO,
    CLK_I2S_AUXSRC_PLL_AUDIO_SEC,
};
#define CLK_I2S_DIV_INT_MAX     0x10000     /* which DIV_INT has as 0 */

#define XOSC_HZ                 (50 * 1000 * 1000)

/* A PLL */
REG32(PLL_CS,                   0x00)
    FIELD(PLL_CS, REFDIV, 0, 6)
    FIELD(PLL_CS, BYPASS, 8, 1)
    FIELD(PLL_CS, LOCK, 31, 1)
#define PLL_CS_WMASK            (R_PLL_CS_REFDIV_MASK | R_PLL_CS_BYPASS_MASK)
REG32(PLL_PWR,                  0x04)
    FIELD(PLL_PWR, PD, 0, 1)
    FIELD(PLL_PWR, DSMPD, 2, 1)
    FIELD(PLL_PWR, VCOPD, 5, 1)
#define PLL_PWR_WMASK           0x3f
REG32(PLL_FBDIV_INT,            0x08)
REG32(PLL_FBDIV_FRAC,           0x0c)
#define PLL_FBDIV_FRAC_WMASK    0xffffff
REG32(PLL_PRIM,                 0x10)
    FIELD(PLL_PRIM, PH_EN, 4, 1)
    FIELD(PLL_PRIM, DIV2, 12, 3)
    FIELD(PLL_PRIM, DIV1, 16, 3)
REG32(PLL_SEC,                  0x14)
    FIELD(PLL_SEC, DIV, 8, 5)
    FIELD(PLL_SEC, RST, 16, 1)
    FIELD(PLL_SEC, IMPL, 31, 1)
REG32(PLL_TERN,                 0x18)       /* the audio PLL's only */

/* SEL is one-hot; a generator without a glitch-free mux has it at 1 */
static uint32_t rp1_clock_sel(int block, hwaddr ctrl_reg, uint32_t ctrl)
{
    if (block == BLOCK_MAIN && ctrl_reg == A_CLK_SYS_CTRL) {
        return BIT(FIELD_EX32(ctrl, CLK_CTRL, SRC));
    }
    return 1;
}

/* A generator's registers, @gen the first, at @base in @block */
static uint32_t rp1_clock_gen_read(const uint32_t *regs, int block,
                                   hwaddr base, hwaddr reg)
{
    unsigned idx = (reg - base) / 4;

    if (idx % CLK_NUM_REGS == CLK_SEL) {
        return rp1_clock_sel(block, reg - 4 * CLK_SEL, regs[reg / 4 - CLK_SEL]);
    }
    return regs[reg / 4];
}

static void rp1_clock_gen_write(uint32_t *regs, hwaddr base, hwaddr reg,
                                RP1Atomic op, uint32_t value)
{
    if ((reg - base) / 4 % CLK_NUM_REGS == CLK_SEL) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: write to read-only register 0x%03"
                      HWADDR_PRIx "\n", __func__, reg);
        return;
    }
    regs[reg / 4] = rp1_atomic_apply(op, regs[reg / 4], value);
}

/* Whether @reg of a PLL exists: only the audio PLL has a third output */
static bool rp1_pll_has_reg(int block, hwaddr reg)
{
    return reg <= A_PLL_SEC || (reg == A_PLL_TERN && block == BLOCK_PLL_AUDIO);
}

static bool rp1_pll_locked(const uint32_t *regs)
{
    uint32_t pwr = regs[R_PLL_PWR];

    return !FIELD_EX32(pwr, PLL_PWR, PD) && !FIELD_EX32(pwr, PLL_PWR, VCOPD);
}

static uint32_t rp1_pll_read(const uint32_t *regs, hwaddr reg)
{
    if (reg == A_PLL_CS) {
        return FIELD_DP32(regs[R_PLL_CS], PLL_CS, LOCK, rp1_pll_locked(regs));
    }
    return regs[reg / 4];
}

static void rp1_pll_write(uint32_t *regs, hwaddr reg, RP1Atomic op,
                          uint32_t value)
{
    value = rp1_atomic_apply(op, regs[reg / 4], value);

    switch (reg) {
    case A_PLL_CS:
        value &= PLL_CS_WMASK;
        break;
    case A_PLL_PWR:
        value &= PLL_PWR_WMASK;
        break;
    case A_PLL_FBDIV_FRAC:
        value &= PLL_FBDIV_FRAC_WMASK;
        break;
    case A_PLL_SEC:
    case A_PLL_TERN:
        value |= R_PLL_SEC_IMPL_MASK;
        break;
    }
    regs[reg / 4] = value;
}

/*
 * The rate of a PLL's core, before its outputs' dividers. BYPASS, which
 * Linux leaves off, makes no difference here.
 */
static uint64_t rp1_pll_core_hz(const uint32_t *regs)
{
    uint32_t refdiv = MAX(FIELD_EX32(regs[R_PLL_CS], PLL_CS, REFDIV), 1);
    uint64_t fbdiv = (uint64_t)(uint16_t)regs[R_PLL_FBDIV_INT] << 24 |
                     regs[R_PLL_FBDIV_FRAC];

    if (!rp1_pll_locked(regs)) {
        return 0;
    }
    return muldiv64(fbdiv, XOSC_HZ, refdiv << 24);
}

/* The period of clk_i2s, as a Clock has it: 0 when it is stopped */
static uint64_t rp1_clk_i2s_period(const RP1ClocksState *s)
{
    const uint32_t *gen = &s->main[R_CLK_I2S_CTRL];
    const uint32_t *pll = s->pll[BLOCK_PLL_AUDIO - BLOCK_PLL_SYS];
    uint32_t div = gen[CLK_DIV_INT] % CLK_I2S_DIV_INT_MAX ?:
                   CLK_I2S_DIV_INT_MAX;
    uint64_t source_hz;

    switch (FIELD_EX32(gen[CLK_CTRL], CLK_CTRL, AUXSRC)) {
    case CLK_I2S_AUXSRC_XOSC:
        source_hz = XOSC_HZ;
        break;
    case CLK_I2S_AUXSRC_PLL_AUDIO:
        source_hz = rp1_pll_core_hz(pll);
        div *= MAX(FIELD_EX32(pll[R_PLL_PRIM], PLL_PRIM, DIV1), 1) *
               MAX(FIELD_EX32(pll[R_PLL_PRIM], PLL_PRIM, DIV2), 1);
        break;
    case CLK_I2S_AUXSRC_PLL_AUDIO_SEC:
        source_hz = FIELD_EX32(pll[R_PLL_SEC], PLL_SEC, RST) ?
                    0 : rp1_pll_core_hz(pll);
        div *= MAX(FIELD_EX32(pll[R_PLL_SEC], PLL_SEC, DIV), 1);
        break;
    default:
        source_hz = 0;
        break;
    }
    /* No PLL is outside of these, and the result fits */
    if (!FIELD_EX32(gen[CLK_CTRL], CLK_CTRL, ENABLE) || source_hz < 1000000 ||
        source_hz > UINT32_MAX) {
        return 0;
    }
    return muldiv64(CLOCK_PERIOD_1SEC, div, source_hz);
}

static uint64_t rp1_clocks_read(void *opaque, hwaddr offset, unsigned size)
{
    RP1ClocksState *s = RP1_CLOCKS(opaque);
    int block = offset / RP1_CLOCKS_BLOCK_SIZE;
    hwaddr reg = rp1_atomic_reg(offset);
    uint32_t value = 0;
    bool known = true;

    if (block >= BLOCK_PLL_SYS) {
        known = rp1_pll_has_reg(block, reg);
        if (known) {
            value = rp1_pll_read(s->pll[block - BLOCK_PLL_SYS], reg);
        }
    } else if (block == BLOCK_VIDEO) {
        known = reg < RP1_CLOCKS_VIDEO_REGS;
        if (known) {
            value = rp1_clock_gen_read(s->video, block, 0, reg);
        }
    } else {
        switch (reg) {
        case A_CLK_SYS_CTRL ... A_CLK_GP5_SEL:
            value = rp1_clock_gen_read(s->main, block, A_CLK_SYS_CTRL, reg);
            break;
        case A_GPCLK_OE_CTRL:
        case A_CLK_SYS_RESUS_CTRL:
        case A_CLK_SLOW_SYS_RESUS_CTRL:
        case A_FC0_REF_KHZ ... A_FC0_SRC:
            value = s->main[reg / 4];
            break;
        default:
            known = false;
            break;
        }
    }

    if (!known) {
        qemu_log_mask(LOG_UNIMP, "%s: unmodelled register 0x%05" HWADDR_PRIx
                      "\n", __func__, offset);
    }
    trace_rp1_clocks_read(offset, value);
    return value;
}

static void rp1_clocks_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    RP1ClocksState *s = RP1_CLOCKS(opaque);
    int block = offset / RP1_CLOCKS_BLOCK_SIZE;
    RP1Atomic op = rp1_atomic_op(offset);
    hwaddr reg = rp1_atomic_reg(offset);
    bool known = true;

    trace_rp1_clocks_write(offset, value);

    if (block >= BLOCK_PLL_SYS) {
        known = rp1_pll_has_reg(block, reg);
        if (known) {
            rp1_pll_write(s->pll[block - BLOCK_PLL_SYS], reg, op, value);
        }
    } else if (block == BLOCK_VIDEO) {
        known = reg < RP1_CLOCKS_VIDEO_REGS;
        if (known) {
            rp1_clock_gen_write(s->video, 0, reg, op, value);
        }
    } else {
        switch (reg) {
        case A_GPCLK_OE_CTRL:
            s->main[reg / 4] = rp1_atomic_apply(op, s->main[reg / 4], value) &
                               GPCLK_OE_CTRL_WMASK;
            break;
        case A_CLK_SYS_CTRL ... A_CLK_GP5_SEL:
            rp1_clock_gen_write(s->main, A_CLK_SYS_CTRL, reg, op, value);
            break;
        case A_CLK_SYS_RESUS_CTRL:
        case A_CLK_SLOW_SYS_RESUS_CTRL:
        case A_FC0_REF_KHZ ... A_FC0_SRC:
            s->main[reg / 4] = rp1_atomic_apply(op, s->main[reg / 4], value);
            break;
        default:
            known = false;
            break;
        }
    }

    if (!known) {
        qemu_log_mask(LOG_UNIMP, "%s: unmodelled register 0x%05" HWADDR_PRIx
                      "\n", __func__, offset);
    }
    clock_update(s->clk_i2s, rp1_clk_i2s_period(s));
}

static const MemoryRegionOps rp1_clocks_ops = {
    .read = rp1_clocks_read,
    .write = rp1_clocks_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

/*
 * RP1's own boot code runs before the host sees the chip, so this is what
 * it leaves: the system PLL and clock at the 1 GHz and 200 MHz of the
 * datasheet's section 2.5.2, whose dividers the device tree asks for too;
 * clk_uart from the 50 MHz crystal; the other PLLs as an RP2040's are after
 * a reset. Unverified (PLAN.md P31).
 */
static void rp1_clocks_reset_hold(Object *obj, ResetType type)
{
    RP1ClocksState *s = RP1_CLOCKS(obj);
    uint32_t *sys = s->pll[0];

    memset(s->main, 0, sizeof(s->main));
    memset(s->video, 0, sizeof(s->video));
    for (int i = R_CLK_SYS_CTRL; i <= R_CLK_GP5_SEL; i += CLK_NUM_REGS) {
        s->main[i + CLK_DIV_INT] = 1;
    }
    for (int i = 0; i < ARRAY_SIZE(s->video); i += CLK_NUM_REGS) {
        s->video[i + CLK_DIV_INT] = 1;
    }
    s->main[R_CLK_SYS_CTRL] = R_CLK_CTRL_ENABLE_MASK | CLK_SYS_SRC_PLL_SYS;
    s->main[R_CLK_SLOW_SYS_CTRL] = R_CLK_CTRL_ENABLE_MASK;
    s->main[R_CLK_UART_CTRL] = R_CLK_CTRL_ENABLE_MASK |
        CLK_UART_AUXSRC_XOSC << R_CLK_CTRL_AUXSRC_SHIFT;

    for (int i = 0; i < RP1_CLOCKS_NUM_PLLS; i++) {
        uint32_t *pll = s->pll[i];

        pll[R_PLL_CS] = 1;
        pll[R_PLL_PWR] = 0x2d;
        pll[R_PLL_FBDIV_INT] = 0;
        pll[R_PLL_FBDIV_FRAC] = 0;
        pll[R_PLL_PRIM] = 7 << R_PLL_PRIM_DIV1_SHIFT |
                          7 << R_PLL_PRIM_DIV2_SHIFT;
        pll[R_PLL_SEC] = pll[R_PLL_TERN] = R_PLL_SEC_IMPL_MASK |
                                           R_PLL_SEC_RST_MASK |
                                           8 << R_PLL_SEC_DIV_SHIFT;
    }
    sys[R_PLL_PWR] = R_PLL_PWR_DSMPD_MASK;
    sys[R_PLL_FBDIV_INT] = 20;
    sys[R_PLL_PRIM] = 5 << R_PLL_PRIM_DIV1_SHIFT |
                      1 << R_PLL_PRIM_DIV2_SHIFT | R_PLL_PRIM_PH_EN_MASK;
    sys[R_PLL_SEC] = R_PLL_SEC_IMPL_MASK | 8 << R_PLL_SEC_DIV_SHIFT;

    clock_update(s->clk_i2s, rp1_clk_i2s_period(s));
}

static void rp1_clocks_init(Object *obj)
{
    RP1ClocksState *s = RP1_CLOCKS(obj);

    memory_region_init_io(&s->iomem, obj, &rp1_clocks_ops, s, "rp1.clocks",
                          RP1_CLOCKS_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    s->clk_i2s = qdev_init_clock_out(DEVICE(obj), "i2s");
}

/* The clock's user has migrated its own copy */
static int rp1_clocks_post_load(void *opaque, int version_id)
{
    RP1ClocksState *s = RP1_CLOCKS(opaque);

    clock_set(s->clk_i2s, rp1_clk_i2s_period(s));
    return 0;
}

static const VMStateDescription vmstate_rp1_clocks = {
    .name = TYPE_RP1_CLOCKS,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = rp1_clocks_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(main, RP1ClocksState, RP1_CLOCKS_MAIN_REGS / 4),
        VMSTATE_UINT32_ARRAY(video, RP1ClocksState, RP1_CLOCKS_VIDEO_REGS / 4),
        VMSTATE_UINT32_2DARRAY(pll, RP1ClocksState, RP1_CLOCKS_NUM_PLLS,
                               RP1_CLOCKS_PLL_REGS / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void rp1_clocks_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = rp1_clocks_reset_hold;
    dc->vmsd = &vmstate_rp1_clocks;
    dc->desc = "Raspberry Pi RP1 clocks";
}

static const TypeInfo rp1_clocks_types[] = {
    {
        .name           = TYPE_RP1_CLOCKS,
        .parent         = TYPE_SYS_BUS_DEVICE,
        .instance_size  = sizeof(RP1ClocksState),
        .instance_init  = rp1_clocks_init,
        .class_init     = rp1_clocks_class_init,
    },
};

DEFINE_TYPES(rp1_clocks_types)
