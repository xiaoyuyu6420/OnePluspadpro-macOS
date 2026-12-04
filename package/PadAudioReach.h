/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* OPD2404 (SM8650) AudioReach APM commands for Secondary TDM speaker playback
 * (8 slots x 32-bit @ 48 kHz -> 6x AW88261 smart PAs).
 * Hardware parameters extracted verbatim from bound OPD2404 acdb_cal.acdb:
 *   MODULE_ID_TDM_SINK (0x0700100E)
 *   PARAM_ID_TDM_INTF_CFG (0x0800101B): LPAIF=0, SECONDARY=1, SHORT_SYNC|INTERNAL,
 *     slot_mask=0xff, num_slots=8, slot_width=32, delay=0, invert=0
 *   PARAM_ID_HW_EP_MF_CFG (0x08001017): 48000 Hz, 32-bit, 8 channels, fixed-point
 *   PARAM_ID_FRAME_SIZE_FACTOR (0x08001018): 1
 *   PARAM_ID_HW_EP_DMA_DATA_ALIGN (0x0800106A): 2 (MSB aligned)
 */
#ifndef PAD_AUDIOREACH_H
#define PAD_AUDIOREACH_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define PAD_AR_APM_IID 1u
#define PAD_AR_OP_GRAPH_OPEN 0x01001000u
#define PAD_AR_OP_GRAPH_PREPARE 0x01001001u
#define PAD_AR_OP_GRAPH_START 0x01001002u
#define PAD_AR_OP_GRAPH_STOP 0x01001003u
#define PAD_AR_OP_GRAPH_CLOSE 0x01001004u
#define PAD_AR_OP_SET_CFG 0x01001006u
#define PAD_AR_OP_MEM_MAP 0x0100100Cu
#define PAD_AR_OP_MEM_UNMAP 0x0100100Du
#define PAD_AR_OP_MEM_MAP_DONE 0x02001001u
#define PAD_AR_OP_WRITE 0x0400100Au
#define PAD_AR_OP_WRITE_DONE 0x05001004u

#define PAD_AR_MOD_WR_SHMEM 0x07001000u
#define PAD_AR_MOD_PCM_CNV 0x07001003u
#define PAD_AR_MOD_PCM_DEC 0x07001005u
#define PAD_AR_MOD_TDM_SINK 0x0700100Eu

#define PAD_AR_SG_PLAY 0x4001u
#define PAD_AR_SG_SPEAKER 0x4005u
#define PAD_AR_IID_PLAY_SHMEM 0x6001u
#define PAD_AR_IID_PLAY_DEC 0x6002u
#define PAD_AR_IID_PLAY_CNV 0x6003u
#define PAD_AR_IID_SPEAKER_TDM 0x6051u

typedef struct {
    uint32_t rate;
    uint16_t bits;
    uint16_t channels;
} PadArFormat;

typedef struct {
    uint32_t opcode, token, src_port;
    uint32_t result_opcode, status;
    uint32_t handle;
    uint64_t address;
} PadArAnswer;

enum {
    PadArUnknown = 0,
    PadArBasicResult = 1,
    PadArMapped = 2,
    PadArWriteDone = 3,
    PadArFrameworkState = 4,
    PadArBad = -1
};

uint32_t pad_ar_open_speaker_device(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token);
uint32_t pad_ar_config_speaker_device(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, const PadArFormat *f);
uint32_t pad_ar_open_playback_stream(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token);
uint32_t pad_ar_config_playback_stream(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, const PadArFormat *f);
uint32_t pad_ar_config_playback_shmem(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, const PadArFormat *f);
uint32_t pad_ar_graph_command(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint32_t opcode, uint32_t sg);
uint32_t pad_ar_map(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint64_t address, uint32_t bytes);
uint32_t pad_ar_unmap(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint32_t handle);
uint32_t pad_ar_write(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint64_t address, uint32_t handle, uint32_t bytes);
int pad_ar_parse(const uint8_t *in, uint32_t length, PadArAnswer *a);

#ifdef __cplusplus
}
#endif
#endif
