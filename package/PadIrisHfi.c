// SPDX-License-Identifier: GPL-2.0-only
#include "PadIrisHfi.h"
#include "QcomIrisSystem.h"
#include "PadIrisBuffers.h"

_Static_assert(QCOM_IRIS_QUEUE_BYTES <= PadIrisSfrOffset, "HFI rings overlap SFR");
_Static_assert(QCOM_IRIS_IFACEQ_QUEUE_SIZE == 819200, "IRIS33 queue geometry");
int pad_iris_hfi_prepare(struct PadIrisHfi *h, volatile uint8_t *memory, uint32_t iova)
{
    if (!memory || !iova || (iova & 4095) || iova > UINT32_MAX - (PadIrisSharedBytes - 1) ||
        qcom_iris_uc_region_size() != PadIrisSharedBytes) return -1;
    *h = (struct PadIrisHfi){.memory = memory, .deviceAddress = iova};
    const struct qcom_iris_queues q = {memory, iova};
    qcom_iris_queues_init(&q, (volatile uint32_t *)(memory + PadIrisSfrOffset));
    volatile uint32_t *map = (volatile uint32_t *)(memory + PadIrisMapOffset);
    map[0] = 1;
    map[11] = PadIrisAon;
    map[12] = 4096;
    map[19] = PadIrisFence;
    map[20] = 4096;
    map[21] = PadIrisTimer;
    map[22] = 4096;
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}

int pad_iris_hfi_init_command(struct PadIrisHfi *h, struct PadIrisReply *reply)
{
    *reply = (struct PadIrisReply){0, HFI_CMD_INIT, h->packetId};
    uint32_t packet[128];
    const struct qcom_iris_queues q = {h->memory, h->deviceAddress};
    // Both SM8650 variants use UBWC_CONFIG(8, 32, 16, 0, 1, 1, 1).
    uint32_t bytes = qcom_iris_system_init((uint8_t *)packet, sizeof(packet), &h->headerId, &h->packetId);
    return bytes ? qcom_iris_queue_write(&q, packet, bytes) : -1;
}

int pad_iris_hfi_session(struct PadIrisHfi *h, enum PadIrisAction action, uint32_t session, uint32_t codec,
                         uint32_t width, uint32_t height, struct PadIrisReply *expected)
{
    if (!session || codec < 1 || codec > 4) return -1;
    uint32_t packet[128];
    const struct qcom_iris_queues q = {h->memory, h->deviceAddress};
    struct qcom_iris_hfi_writer w;
    qcom_iris_hfi_begin(&w, (uint8_t *)packet, sizeof(packet), action == PadIrisOpen ? 0 : session, h->headerId++);
    const unsigned request = HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED;
    if (action == PadIrisConfigure) {
        struct PadIrisBufferLayout layout;
        if (pad_iris_layout(codec, width, height, 4, 2, &layout)) return -1;
        uint32_t resolution = width << 16 | height, format = HFI_COLOR_FMT_NV12;
        uint32_t planes[2] = {layout.stride << 16 | layout.yLines, layout.stride << 16 | layout.uvLines};
        qcom_iris_hfi_add(&w, HFI_PROP_CODEC, 0, HFI_PAYLOAD_U32_ENUM, HFI_PORT_NONE, h->packetId++, &codec, 4);
        qcom_iris_hfi_add(&w, HFI_PROP_BITSTREAM_RESOLUTION, 0, HFI_PAYLOAD_32_PACKED, HFI_PORT_BITSTREAM,
                          h->packetId++, &resolution, 4);
        qcom_iris_hfi_add(&w, HFI_PROP_COLOR_FORMAT, 0, HFI_PAYLOAD_U32_ENUM, HFI_PORT_RAW, h->packetId++, &format, 4);
        qcom_iris_hfi_add(&w, HFI_PROP_LINEAR_STRIDE_SCANLINE, 0, HFI_PAYLOAD_U64, HFI_PORT_RAW,
                          h->packetId++, planes, sizeof(planes));
    } else if (action == PadIrisOpen || action == PadIrisClose) {
        const int open = action == PadIrisOpen;
        *expected = (struct PadIrisReply){session, open ? HFI_CMD_OPEN : HFI_CMD_CLOSE, h->packetId};
        qcom_iris_hfi_add(&w, expected->command, open ? request : request | HFI_HOST_FLAGS_NON_DISCARDABLE,
                          open ? HFI_PAYLOAD_U32 : HFI_PAYLOAD_NONE, HFI_PORT_NONE, h->packetId++,
                          open ? &session : NULL, open ? 4 : 0);
    } else return -1;
    uint32_t bytes = qcom_iris_hfi_size(&w);
    return bytes ? qcom_iris_queue_write(&q, packet, bytes) : -1;
}

int pad_iris_hfi_response(struct PadIrisHfi *h, const struct PadIrisReply *expected, uint32_t *last_type)
{
    uint32_t words[QCOM_IRIS_CORE_PKT_SIZE / 4];
    const struct qcom_iris_queues q = {h->memory, h->deviceAddress};
    int size = qcom_iris_queue_read(&q, QcomIrisMsgQ, words, sizeof(words));
    if (size <= 0) return size;
    if (!qcom_iris_hfi_valid(words, (uint32_t)size)) return -1;
    uint32_t session = ((struct qcom_iris_hfi_header *)words)->session_id;
    int matched = 0;
    for (const struct qcom_iris_hfi_packet *p = qcom_iris_hfi_next(words, NULL); p; p = qcom_iris_hfi_next(words, p)) {
        *last_type = p->type;
        if (p->flags & (HFI_FW_FLAGS_SYSTEM_ERROR | HFI_FW_FLAGS_SESSION_ERROR) ||
            (p->type > HFI_SYSTEM_ERROR_BEGIN && p->type < HFI_SYSTEM_ERROR_END))
            return -1;
        if (session == expected->session && p->type == expected->command && p->packet_id == expected->packet) {
            if (!(p->flags & HFI_FW_FLAGS_SUCCESS)) return -1;
            matched = 1;
        }
    }
    return matched;
}
