/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "PadAw882xx.h"

/* Six AW88261 amplifiers on OPD2404:
 *   Bus 0 (qupv3_hub_i2c4 @ 0x00990000): Left speakers  (0x34=ch0, 0x35=ch2, 0x37=ch6)
 *   Bus 1 (qupv3_hub_i2c7 @ 0x0099c000): Right speakers (0x34=ch1, 0x35=ch3, 0x37=ch5)
 */
const PadAwAmpInfo pad_aw_amps[PAD_AW_AMPS] = {
    { 0, 0x34, 0, 0, 0x0014u, 0x35e8u, 0x5000u, 0x00f6u, 0x896cu }, /* dev0: Left Top */
    { 1, 0x34, 1, 1, 0x0014u, 0x35e8u, 0x5111u, 0x00f6u, 0x896cu }, /* dev1: Right Top */
    { 0, 0x35, 2, 0, 0x0014u, 0x39e8u, 0x5222u, 0x00f7u, 0x896cu }, /* dev2: Left Bottom */
    { 1, 0x35, 3, 1, 0x0014u, 0x39e8u, 0x5333u, 0x00f7u, 0x896cu }, /* dev3: Right Bottom */
    { 1, 0x37, 5, 1, 0x004cu, 0x35e8u, 0x5555u, 0x00f6u, 0x8958u }, /* dev5: Right High */
    { 0, 0x37, 6, 0, 0x004cu, 0x39e8u, 0x5666u, 0x00f7u, 0x8958u }, /* dev6: Left High */
};

typedef struct { uint8_t reg; uint16_t val; } RegPair;

/* Common 51 registers verbatim from OPD2404 /odm/firmware/aw882xx_acf.bin (Music profile).
 * Per-amp registers (0x04, 0x05, 0x06, 0x07, 0x08, 0x61) are applied from pad_aw_amps[]. */
static const RegPair kCommonRegs[] = {
    { 0x03u, 0xffffu },
    { 0x09u, 0x626du }, { 0x0au, 0x0964u }, { 0x0bu, 0x2590u }, { 0x0cu, 0x1c64u },
    { 0x0du, 0x005bu }, { 0x0eu, 0x4a9bu }, { 0x0fu, 0x5264u }, { 0x10u, 0x5008u },
    { 0x11u, 0x1f20u }, { 0x12u, 0x002bu }, { 0x13u, 0x2102u }, { 0x14u, 0xc003u },
    { 0x15u, 0x0643u }, { 0x16u, 0x000au },
    { 0x30u, 0x460cu }, { 0x31u, 0xc989u }, { 0x32u, 0x3541u }, { 0x33u, 0x4db8u },
    { 0x34u, 0xd6f9u }, { 0x35u, 0x7aceu }, { 0x36u, 0xec7cu }, { 0x37u, 0xf18cu },
    { 0x38u, 0x0800u }, { 0x3au, 0x8884u }, { 0x3bu, 0x0666u }, { 0x3cu, 0x0ed2u },
    { 0x3du, 0x0663u }, { 0x3eu, 0x01aeu }, { 0x3fu, 0x0505u }, { 0x40u, 0xffa0u },
    { 0x51u, 0x00f3u }, { 0x52u, 0x3ee8u }, { 0x53u, 0x8005u }, { 0x54u, 0x1708u },
    { 0x55u, 0x0202u }, { 0x56u, 0x3800u }, { 0x57u, 0x84c9u }, { 0x58u, 0x41d6u },
    { 0x59u, 0x0000u }, { 0x5au, 0x0000u }, { 0x5bu, 0x01c0u }, { 0x5cu, 0x0049u },
    { 0x60u, 0x0fcdu }, { 0x62u, 0x4a40u }, { 0x63u, 0x6077u }, { 0x64u, 0x0053u },
    { 0x65u, 0x5ca1u }, { 0x66u, 0x40f9u }, { 0x67u, 0x508eu }, { 0x68u, 0x0048u },
};

int pad_aw_init_amp(const PadAwIo *io, unsigned idx, uint16_t *chip_id_out)
{
    if (!io || idx >= PAD_AW_AMPS) return -1;
    const PadAwAmpInfo *a = &pad_aw_amps[idx];
    uint16_t id = 0;
    if (io->read16(io->ctx, a->bus, a->addr, PAD_AW_REG_ID, &id) != 0) return -2;
    if (chip_id_out) *chip_id_out = id;
    if (id != PAD_AW_CHIP_ID) return -3;

    /* Soft reset + PID 0x2113 init sequence from oplus_audio_aw882xx.ko */
    if (io->write16(io->ctx, a->bus, a->addr, PAD_AW_REG_ID, 0x55aau) != 0) return -4;
    io->sleep_ms(io->ctx, 2);
    if (io->write16(io->ctx, a->bus, a->addr, 0x73u, 0x1d40u) != 0) return -5;
    io->sleep_ms(io->ctx, 3);

    /* Apply OPD2404 ACF profile in idle/muted state */
    if (io->write16(io->ctx, a->bus, a->addr, PAD_AW_REG_SYSCTRL, PAD_AW_SYSCTRL_IDLE) != 0) return -6;
    if (io->write16(io->ctx, a->bus, a->addr, PAD_AW_REG_SYSCTRL2, a->reg05) != 0) return -6;
    if (io->write16(io->ctx, a->bus, a->addr, PAD_AW_REG_I2SCTRL1, a->reg06) != 0) return -6;
    if (io->write16(io->ctx, a->bus, a->addr, PAD_AW_REG_I2SCTRL2, a->reg07) != 0) return -6;
    if (io->write16(io->ctx, a->bus, a->addr, PAD_AW_REG_I2SCTRL3, (uint16_t)(a->reg08 & ~0x0040u)) != 0) return -6;
    if (io->write16(io->ctx, a->bus, a->addr, 0x61u, a->reg61) != 0) return -6;

    for (unsigned i = 0; i < sizeof(kCommonRegs) / sizeof(kCommonRegs[0]); ++i) {
        if (io->write16(io->ctx, a->bus, a->addr, kCommonRegs[i].reg, kCommonRegs[i].val) != 0) return -7;
    }
    return 0;
}

int pad_aw_power_up_amp(const PadAwIo *io, unsigned idx, uint16_t *sysst_out)
{
    if (!io || idx >= PAD_AW_AMPS) return -1;
    const PadAwAmpInfo *a = &pad_aw_amps[idx];
    uint16_t st = 0;

    /* Enable bit 6 of reg 0x08 (active stream enable) */
    if (io->write16(io->ctx, a->bus, a->addr, PAD_AW_REG_I2SCTRL3, a->reg08) != 0) return -2;

    /* Clear PWDN (bit 0) while keeping AMPPD, HMUTE, ULS_HMUTE asserted */
    uint16_t ctrl = PAD_AW_SYSCTRL_ACTIVE | PAD_AW_SYSCTRL_AMPPD | PAD_AW_SYSCTRL_HMUTE | PAD_AW_SYSCTRL_ULS_HMUTE;
    if (io->write16(io->ctx, a->bus, a->addr, PAD_AW_REG_SYSCTRL, ctrl) != 0) return -3;
    io->sleep_ms(io->ctx, 2);

    /* Wait for PLLS | CLKS (0x0011) in SYSST (0x01) */
    int pll_ok = 0;
    for (unsigned i = 0; i < 15; ++i) {
        if (io->read16(io->ctx, a->bus, a->addr, PAD_AW_REG_SYSST, &st) == 0 &&
            (st & PAD_AW_SYSST_PLL_MASK) == PAD_AW_SYSST_PLL_MASK) {
            pll_ok = 1;
            break;
        }
        io->sleep_ms(io->ctx, 2);
    }

    /* Clear AMPPD (bit 1) to enable boost & class-D stage */
    ctrl &= (uint16_t)~PAD_AW_SYSCTRL_AMPPD;
    if (io->write16(io->ctx, a->bus, a->addr, PAD_AW_REG_SYSCTRL, ctrl) != 0) return -4;
    io->sleep_ms(io->ctx, 2);

    /* Wait for PLLS | CLKS | SWS | BSTS (0x0311) */
    for (unsigned i = 0; i < 10; ++i) {
        if (io->read16(io->ctx, a->bus, a->addr, PAD_AW_REG_SYSST, &st) == 0 &&
            (st & PAD_AW_SYSST_ST_MASK) == PAD_AW_SYSST_ST_MASK) {
            break;
        }
        io->sleep_ms(io->ctx, 2);
    }

    /* Clear HMUTE (bit 8) and ULS_HMUTE (bit 14) */
    if (io->write16(io->ctx, a->bus, a->addr, PAD_AW_REG_SYSCTRL, PAD_AW_SYSCTRL_ACTIVE) != 0) return -5;
    if (sysst_out) *sysst_out = st;
    return pll_ok ? 0 : -6;
}

int pad_aw_power_down_amp(const PadAwIo *io, unsigned idx)
{
    if (!io || idx >= PAD_AW_AMPS) return -1;
    const PadAwAmpInfo *a = &pad_aw_amps[idx];

    /* Assert HMUTE + ULS_HMUTE */
    uint16_t ctrl = PAD_AW_SYSCTRL_ACTIVE | PAD_AW_SYSCTRL_HMUTE | PAD_AW_SYSCTRL_ULS_HMUTE;
    if (io->write16(io->ctx, a->bus, a->addr, PAD_AW_REG_SYSCTRL, ctrl) != 0) return -2;
    io->sleep_ms(io->ctx, 5);

    /* Assert AMPPD */
    ctrl |= PAD_AW_SYSCTRL_AMPPD;
    if (io->write16(io->ctx, a->bus, a->addr, PAD_AW_REG_SYSCTRL, ctrl) != 0) return -3;
    io->sleep_ms(io->ctx, 2);

    /* Clear bit 6 of reg 0x08 */
    (void)io->write16(io->ctx, a->bus, a->addr, PAD_AW_REG_I2SCTRL3, (uint16_t)(a->reg08 & ~0x0040u));
    io->sleep_ms(io->ctx, 1);

    /* Assert PWDN */
    if (io->write16(io->ctx, a->bus, a->addr, PAD_AW_REG_SYSCTRL, PAD_AW_SYSCTRL_IDLE) != 0) return -4;
    return 0;
}

int pad_aw_read_status(const PadAwIo *io, unsigned idx, uint16_t *sysst, uint16_t *sysint)
{
    if (!io || idx >= PAD_AW_AMPS) return -1;
    const PadAwAmpInfo *a = &pad_aw_amps[idx];
    if (sysst && io->read16(io->ctx, a->bus, a->addr, PAD_AW_REG_SYSST, sysst) != 0) return -2;
    if (sysint && io->read16(io->ctx, a->bus, a->addr, PAD_AW_REG_SYSINT, sysint) != 0) return -3;
    return 0;
}
