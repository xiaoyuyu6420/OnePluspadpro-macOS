// SPDX-License-Identifier: GPL-2.0-only
#include "PadIrisBuffers.h"
#include "vendor/hfi_buffer_iris33.h"

static uint32_t ceil_div(uint32_t n, uint32_t d) { return (n + d - 1) / d; }
static uint32_t round_up(uint32_t n, uint32_t a) { return ceil_div(n, a) * a; }

int pad_iris_layout(unsigned codec, uint32_t w, uint32_t h, uint32_t minimum_output,
                    uint32_t stage, struct PadIrisBufferLayout *b)
{
    if (!b || codec < HFI_CODEC_DECODE_AVC || codec > HFI_CODEC_ENCODE_HEVC ||
        !minimum_output || minimum_output > 32 || (stage != 1 && stage != 2)) return -1;
    const unsigned min_dim = codec == HFI_CODEC_ENCODE_AVC ? 128 : 96;
    if (w < min_dim || h < min_dim || w > 8192 || h > 8192 || (w | h) & 1 ||
        ceil_div(w, 16) * ceil_div(h, 16) > 138240) return -1;
    *b = (struct PadIrisBufferLayout){0};
    b->stride = round_up(w, 128);
    b->yLines = round_up(h, 32);
    b->uvLines = round_up(ceil_div(h, 2), 16);
    b->raw = round_up(b->stride * (b->yLines + b->uvLines), 4096);
    const unsigned pipes = 4, delay = 2, rc = HFI_RC_VBR_CFR;
    if (codec == HFI_CODEC_DECODE_AVC || codec == HFI_CODEC_DECODE_HEVC) {
        const uint32_t refs = minimum_output > delay + 1 ? minimum_output : delay + 1;
        b->references = minimum_output;
        if (codec == HFI_CODEC_DECODE_AVC) {
            HFI_BUFFER_BIN_H264D(b->bin, w, h, 0, delay, pipes);
            HFI_BUFFER_COMV_H264D(b->comv, w, h, refs);
            HFI_BUFFER_NON_COMV_H264D(b->nonComv, w, h, pipes);
            HFI_BUFFER_LINE_H264D(b->line, w, h, 1, pipes);
            HFI_BUFFER_PERSIST_H264D(b->persist, 0);
        } else {
            HFI_BUFFER_BIN_H265D(b->bin, w, h, 0, delay, pipes);
            HFI_BUFFER_COMV_H265D(b->comv, w, h, refs);
            HFI_BUFFER_NON_COMV_H265D(b->nonComv, w, h, pipes);
            HFI_BUFFER_LINE_H265D(b->line, w, h, 1, pipes);
            HFI_BUFFER_PERSIST_H265D(b->persist, 0);
        }
        const uint32_t ys = b->stride, yl = b->yLines, uvl = round_up(ceil_div(h, 2), 32);
        const uint32_t ym = round_up(ceil_div(w, 32), 64), yml = round_up(ceil_div(h, 8), 16);
        const uint32_t um = round_up(ceil_div(ceil_div(w, 2), 16), 64);
        const uint32_t uml = round_up(ceil_div(ceil_div(h, 2), 8), 16);
        const unsigned interlace = codec == HFI_CODEC_DECODE_AVC && w <= 1920 && h <= 1088;
        HFI_NV12_UBWC_IL_CALC_BUF_SIZE_V2(b->dpb, w, h, ys, yl, ys, uvl, ym, yml, um, uml, interlace);
    } else {
        // No B-frames, LTR, enhancement layers, rotation or scaling in this profile.
        b->references = 2; /* one reference plus the picture under reconstruction */
        if (codec == HFI_CODEC_ENCODE_AVC) {
            HFI_BUFFER_BIN_H264E(b->bin, rc, w, h, stage, pipes, 0, 0u);
            HFI_BUFFER_COMV_H264E(b->comv, w, h, b->references);
            HFI_BUFFER_NON_COMV_H264E(b->nonComv, w, h, pipes);
            HFI_BUFFER_LINE_H264E(b->line, w, h, 0, pipes);
            HFI_BUFFER_DPB_H264E(b->dpb, w, h);
        } else {
            HFI_BUFFER_BIN_H265E(b->bin, rc, w, h, stage, pipes, HFI_H265_PROFILE_MAIN, 0u);
            HFI_BUFFER_COMV_H265E(b->comv, w, h, b->references);
            HFI_BUFFER_NON_COMV_H265E(b->nonComv, w, h, pipes);
            HFI_BUFFER_LINE_H265E(b->line, w, h, 0, pipes);
            HFI_BUFFER_DPB_H265E(b->dpb, w, h, 0);
        }
        HFI_BUFFER_ARP_ENC(b->arp);
        // OnePlus sizes the HEVC bitstream output for the ten-bit worst case.
        HFI_BUFFER_BITSTREAM_ENC(b->bitstream, w, h, rc, codec == HFI_CODEC_ENCODE_HEVC);
        b->bitstream = round_up(b->bitstream, 4096);
    }
    return 0;
}
