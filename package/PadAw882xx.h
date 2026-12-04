/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* OPD2404 6x Awinic AW88261 (PID 0x2113) smart speaker amplifier driver.
 * Register tuning tables and bitfields extracted verbatim from bound OPD2404
 * /odm/firmware/aw882xx_acf.bin and /vendor/lib/modules/oplus_audio_aw882xx.ko.
 */
#ifndef PAD_AW882XX_H
#define PAD_AW882XX_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define PAD_AW_AMPS 6u
#define PAD_AW_CHIP_ID 0x2113u

#define PAD_AW_REG_ID       0x00u
#define PAD_AW_REG_SYSST    0x01u
#define PAD_AW_REG_SYSINT   0x02u
#define PAD_AW_REG_SYSINTM  0x03u
#define PAD_AW_REG_SYSCTRL  0x04u
#define PAD_AW_REG_SYSCTRL2 0x05u
#define PAD_AW_REG_I2SCTRL1 0x06u
#define PAD_AW_REG_I2SCTRL2 0x07u
#define PAD_AW_REG_I2SCTRL3 0x08u

/* SYSCTRL (0x04) control bits for PID 0x2113 */
#define PAD_AW_SYSCTRL_ACTIVE    0x3250u
#define PAD_AW_SYSCTRL_PWDN      0x0001u
#define PAD_AW_SYSCTRL_AMPPD     0x0002u
#define PAD_AW_SYSCTRL_HMUTE     0x0100u
#define PAD_AW_SYSCTRL_ULS_HMUTE 0x4000u
#define PAD_AW_SYSCTRL_IDLE      (PAD_AW_SYSCTRL_ACTIVE | PAD_AW_SYSCTRL_PWDN | PAD_AW_SYSCTRL_AMPPD | PAD_AW_SYSCTRL_HMUTE | PAD_AW_SYSCTRL_ULS_HMUTE)

/* SYSST (0x01) status bits for PID 0x2113 */
#define PAD_AW_SYSST_PLL_MASK 0x0011u /* PLLS | CLKS */
#define PAD_AW_SYSST_ST_MASK  0x0311u /* PLLS | CLKS | SWS | BSTS */

typedef struct {
    uint8_t bus;          /* 0 = qupv3_hub_i2c4 (0x990000, Left), 1 = qupv3_hub_i2c7 (0x99c000, Right) */
    uint8_t addr;         /* 7-bit I2C address: 0x34, 0x35, 0x37 */
    uint8_t tdm_slot;     /* TDM RX slot: 0, 1, 2, 3, 5, 6 */
    uint8_t is_right;     /* 0 = Left channel, 1 = Right channel */
    uint16_t reg05;       /* SYSCTRL2 / volume (-2.5 dB woofers, -7.5 dB tweeters) */
    uint16_t reg06;       /* I2SCTRL1 */
    uint16_t reg07;       /* I2SCTRL2 (slot map) */
    uint16_t reg08;       /* I2SCTRL3 (bit 6 = 0x0040 active enable) */
    uint16_t reg61;       /* per-speaker calibration */
} PadAwAmpInfo;

typedef struct {
    void *ctx;
    int (*read16)(void *ctx, uint8_t bus, uint8_t addr, uint8_t reg, uint16_t *out);
    int (*write16)(void *ctx, uint8_t bus, uint8_t addr, uint8_t reg, uint16_t val);
    void (*sleep_ms)(void *ctx, uint32_t ms);
} PadAwIo;

extern const PadAwAmpInfo pad_aw_amps[PAD_AW_AMPS];

/* Identifies chip (expects 0x2113), soft-resets, and writes the 57-register OPD2404 ACF profile in idle/muted state. */
int pad_aw_init_amp(const PadAwIo *io, unsigned idx, uint16_t *chip_id_out);

/* Powers up and unmutes one amp (requires active Secondary TDM BCLK/WS). Returns 0 on success; *sysst_out receives final SYSST. */
int pad_aw_power_up_amp(const PadAwIo *io, unsigned idx, uint16_t *sysst_out);

/* Mutes and powers down one amp cleanly. */
int pad_aw_power_down_amp(const PadAwIo *io, unsigned idx);

/* Reads SYSST (0x01) and SYSINT (0x02). */
int pad_aw_read_status(const PadAwIo *io, unsigned idx, uint16_t *sysst, uint16_t *sysint);

#ifdef __cplusplus
}
#endif
#endif
