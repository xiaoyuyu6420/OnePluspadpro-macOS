// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdint.h>

// Eight-bit progressive NV12. Counts reported in a decoder settings-change
// event may increase the reference-picture and motion-vector allocations.
struct PadIrisBufferLayout {
    uint32_t stride, yLines, uvLines, raw, bitstream;
    uint32_t bin, comv, nonComv, line, persist, dpb, arp, references;
};
#ifdef __cplusplus
extern "C" {
#endif
int pad_iris_layout(unsigned codec, uint32_t width, uint32_t height, uint32_t minimum_output,
                    uint32_t stage, struct PadIrisBufferLayout *);
#ifdef __cplusplus
}
#endif
