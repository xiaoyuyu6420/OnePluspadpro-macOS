/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "PadAudioReach.h"
#include "../sources/UniXNU-sheng/package/ShengGpr.h"

#define PARAM_HEADER 16u
#define CMD_HEADER 16u
#define PARAM_CONTAINER_CONFIG 0x08001000u
#define PARAM_SG_CONFIG 0x08001001u
#define PARAM_MODULE_LIST 0x08001002u
#define PARAM_MODULE_PROP 0x08001003u
#define PARAM_MODULE_CONN 0x08001004u
#define PARAM_SG_LIST 0x08001005u
#define PARAM_PCM_OUTPUT 0x08001008u
#define PARAM_MEDIA_FORMAT 0x0800100Cu
#define PROP_SG_PERF 0x0800100Eu
#define PROP_SG_DIRECTION 0x0800100Fu
#define PROP_SG_SCENARIO 0x08001010u
#define PROP_CONT_CAPS 0x08001011u
#define PROP_CONT_POS 0x08001012u
#define PROP_CONT_STACK 0x08001013u
#define PROP_CONT_DOMAIN 0x08001014u
#define PROP_PORT_INFO 0x08001015u
#define PARAM_HW_EP_MF 0x08001017u
#define PARAM_FRAME_SIZE_FACTOR 0x08001018u
#define PARAM_TDM_INTF 0x0800101Bu
#define PARAM_DMA_DATA_ALIGN 0x0800106Au
#define CONTAINER_GC 0x0B001001u
#define MEDIA_PCM 0x09001000u
#define PERF_LOW_LATENCY 2u
#define DIR_TX 1u
#define DIR_RX 2u
#define SCENARIO_PLAYBACK 1u
#define POS_STREAM 1u
#define DOMAIN_ADSP 2u
#define STACK 8192u
#define OUT_PORT 1u
#define IN_PORT 2u
#define LPAIF_MAIN 0u
#define TDM_SECONDARY 1u
#define TDM_SHORT_SYNC 1u
#define TDM_SYNC_INTERNAL 1u
#define INTERLEAVED 1u
#define DEINTERLEAVED_UNPACKED 3u

typedef struct { uint8_t *p; uint32_t n, cap; int bad; } W;

static void put8(W *w, uint32_t v) { if (w->n + 1 > w->cap) { w->bad = 1; return; } w->p[w->n++] = (uint8_t)v; }
static void put16(W *w, uint32_t v) { put8(w, v); put8(w, v >> 8); }
static void put32(W *w, uint32_t v) { put16(w, v); put16(w, v >> 16); }
static void pad_to(W *w, uint32_t end) { while (!w->bad && w->n < end) put8(w, 0); }
static uint32_t align8(uint32_t v) { return (v + 7u) & ~7u; }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void set32(W *w, uint32_t at, uint32_t v) {
    if (at + 4 <= w->n) {
        w->p[at] = (uint8_t)v;
        w->p[at + 1] = (uint8_t)(v >> 8);
        w->p[at + 2] = (uint8_t)(v >> 16);
        w->p[at + 3] = (uint8_t)(v >> 24);
    }
}

static void begin(W *w, uint8_t *out, uint32_t capacity, uint32_t port, uint32_t dst, uint32_t token, uint32_t opcode)
{
    w->p = out; w->n = 0; w->cap = capacity < GPR_MAX_PACKET ? capacity : GPR_MAX_PACKET; w->bad = 0;
    put32(w, 0);
    put32(w, GPR_DOMAIN_ADSP | (GPR_DOMAIN_APPS << 8));
    put32(w, port);
    put32(w, dst);
    put32(w, token);
    put32(w, opcode);
}

static uint32_t finish(W *w)
{
    if (w->bad) return 0;
    set32(w, 0, (GPR_VERSION & 0xfu) | ((GPR_HEADER_BYTES / 4u) << 4) | (w->n << 8));
    return w->n;
}

static void cmd_header(W *w, uint32_t payload) { put32(w, 0); put32(w, 0); put32(w, 0); put32(w, payload); }
static uint32_t cmd_payload_start(W *w) { uint32_t at = w->n; cmd_header(w, 0); return at; }
static void cmd_payload_end(W *w, uint32_t at) { set32(w, at + 12u, w->n - at - CMD_HEADER); }
static uint32_t param_begin(W *w, uint32_t iid, uint32_t id) { uint32_t at = w->n; put32(w, iid); put32(w, id); put32(w, 0); put32(w, 0); return at; }
static void param_end(W *w, uint32_t at) { pad_to(w, at + align8(w->n - at)); set32(w, at + 8u, w->n - at - PARAM_HEADER); }

typedef struct { uint32_t id, perf, direction, scenario; } Sg;
typedef struct { uint32_t id, position; } Container;
typedef struct { uint32_t module, iid, inputs, outputs; } Module;
typedef struct { uint32_t from, to; } Link;

static uint32_t graph_open(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token,
                           const Sg *sg, const Container *c,
                           const Module *m, unsigned modules,
                           const Link *l, unsigned links)
{
    W w;
    begin(&w, out, capacity, port, PAD_AR_APM_IID, token, PAD_AR_OP_GRAPH_OPEN);
    const uint32_t cmd = cmd_payload_start(&w);
    uint32_t at = param_begin(&w, PAD_AR_APM_IID, PARAM_SG_CONFIG);
    put32(&w, 1);
    put32(&w, sg->id); put32(&w, 3);
    put32(&w, PROP_SG_PERF); put32(&w, 4); put32(&w, sg->perf);
    put32(&w, PROP_SG_DIRECTION); put32(&w, 4); put32(&w, sg->direction);
    put32(&w, PROP_SG_SCENARIO); put32(&w, 4); put32(&w, sg->scenario);
    param_end(&w, at);

    at = param_begin(&w, PAD_AR_APM_IID, PARAM_CONTAINER_CONFIG);
    put32(&w, 1);
    put32(&w, c->id); put32(&w, 4);
    put32(&w, PROP_CONT_CAPS); put32(&w, 8); put32(&w, 1); put32(&w, CONTAINER_GC);
    put32(&w, PROP_CONT_POS); put32(&w, 4); put32(&w, c->position);
    put32(&w, PROP_CONT_STACK); put32(&w, 4); put32(&w, STACK);
    put32(&w, PROP_CONT_DOMAIN); put32(&w, 4); put32(&w, DOMAIN_ADSP);
    param_end(&w, at);

    at = param_begin(&w, PAD_AR_APM_IID, PARAM_MODULE_LIST);
    put32(&w, 1);
    put32(&w, sg->id); put32(&w, c->id); put32(&w, modules);
    for (unsigned i = 0; i < modules; ++i) { put32(&w, m[i].module); put32(&w, m[i].iid); }
    param_end(&w, at);

    at = param_begin(&w, PAD_AR_APM_IID, PARAM_MODULE_PROP);
    put32(&w, modules);
    for (unsigned i = 0; i < modules; ++i) {
        put32(&w, m[i].iid); put32(&w, 1); put32(&w, PROP_PORT_INFO); put32(&w, 8);
        put32(&w, m[i].inputs); put32(&w, m[i].outputs);
    }
    param_end(&w, at);

    at = param_begin(&w, PAD_AR_APM_IID, PARAM_MODULE_CONN);
    put32(&w, links);
    for (unsigned i = 0; i < links; ++i) {
        put32(&w, l[i].from); put32(&w, OUT_PORT); put32(&w, l[i].to); put32(&w, IN_PORT);
    }
    param_end(&w, at);

    cmd_payload_end(&w, cmd);
    return finish(&w);
}

uint32_t pad_ar_open_speaker_device(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token)
{
    static const Sg sg = { PAD_AR_SG_SPEAKER, PERF_LOW_LATENCY, DIR_TX, SCENARIO_PLAYBACK };
    static const Container c = { PAD_AR_SG_SPEAKER, POS_STREAM };
    static const Module m[] = { { PAD_AR_MOD_TDM_SINK, PAD_AR_IID_SPEAKER_TDM, 1, 0 } };
    return graph_open(out, capacity, port, token, &sg, &c, m, 1, 0, 0);
}

uint32_t pad_ar_open_playback_stream(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token)
{
    static const Sg sg = { PAD_AR_SG_PLAY, PERF_LOW_LATENCY, DIR_RX, SCENARIO_PLAYBACK };
    static const Container c = { PAD_AR_SG_PLAY, POS_STREAM };
    static const Module m[] = {
        { PAD_AR_MOD_WR_SHMEM, PAD_AR_IID_PLAY_SHMEM, 0, 1 },
        { PAD_AR_MOD_PCM_DEC,  PAD_AR_IID_PLAY_DEC,   1, 1 },
        { PAD_AR_MOD_PCM_CNV,  PAD_AR_IID_PLAY_CNV,   1, 1 },
    };
    static const Link l[] = {
        { PAD_AR_IID_PLAY_SHMEM, PAD_AR_IID_PLAY_DEC },
        { PAD_AR_IID_PLAY_DEC,   PAD_AR_IID_PLAY_CNV },
        { PAD_AR_IID_PLAY_CNV,   PAD_AR_IID_SPEAKER_TDM },
    };
    return graph_open(out, capacity, port, token, &sg, &c, m, 3, l, 3);
}

static void channel_map(W *w, unsigned channels)
{
    for (unsigned i = 0; i < channels; ++i) put8(w, i + 1u);
}

uint32_t pad_ar_config_speaker_device(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, const PadArFormat *f)
{
    W w;
    begin(&w, out, capacity, port, PAD_AR_APM_IID, token, PAD_AR_OP_SET_CFG);
    const uint32_t cmd = cmd_payload_start(&w);

    /* PARAM_ID_TDM_INTF_CFG (0x0800101B) - exact 28-byte OPD2404 ACDB payload */
    uint32_t at = param_begin(&w, PAD_AR_IID_SPEAKER_TDM, PARAM_TDM_INTF);
    const uint32_t slot_mask = f->channels >= 32 ? 0xffffffffu : ((1u << f->channels) - 1u);
    put32(&w, LPAIF_MAIN);
    put32(&w, TDM_SECONDARY);
    put16(&w, TDM_SHORT_SYNC);
    put16(&w, TDM_SYNC_INTERNAL);
    put32(&w, slot_mask);
    put16(&w, f->channels);
    put16(&w, f->bits);
    put16(&w, 0); /* sync_data_delay */
    put16(&w, 0); /* sync_invert */
    put16(&w, 0); /* ctrl_data_out_enable */
    put16(&w, 0); /* reserved */
    param_end(&w, at);

    /* PARAM_ID_HW_EP_MF_CFG (0x08001017) */
    at = param_begin(&w, PAD_AR_IID_SPEAKER_TDM, PARAM_HW_EP_MF);
    put32(&w, f->rate);
    put16(&w, f->bits);
    put16(&w, f->channels);
    put32(&w, 1); /* fixed-point */
    param_end(&w, at);

    /* PARAM_ID_FRAME_SIZE_FACTOR (0x08001018) */
    at = param_begin(&w, PAD_AR_IID_SPEAKER_TDM, PARAM_FRAME_SIZE_FACTOR);
    put32(&w, 1);
    param_end(&w, at);

    /* PARAM_ID_HW_EP_DMA_DATA_ALIGN (0x0800106A): 2 = MSB aligned (32-bit TDM) */
    at = param_begin(&w, PAD_AR_IID_SPEAKER_TDM, PARAM_DMA_DATA_ALIGN);
    put32(&w, 2);
    param_end(&w, at);

    cmd_payload_end(&w, cmd);
    return finish(&w);
}

static void pcm_output(W *w, uint32_t iid, const PadArFormat *f, uint32_t interleaving)
{
    const uint32_t at = param_begin(w, iid, PARAM_PCM_OUTPUT);
    put32(w, 1);
    put32(w, MEDIA_PCM);
    put32(w, (16u + f->channels + 3u) & ~3u);
    put16(w, f->bits);
    put16(w, 1); /* LSB aligned */
    put16(w, f->bits);
    put16(w, f->bits - 1u);
    put16(w, 1); /* little endian */
    put16(w, interleaving);
    put16(w, 0);
    put16(w, f->channels);
    channel_map(w, f->channels);
    param_end(w, at);
}

uint32_t pad_ar_config_playback_stream(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, const PadArFormat *f)
{
    W w;
    begin(&w, out, capacity, port, PAD_AR_APM_IID, token, PAD_AR_OP_SET_CFG);
    const uint32_t cmd = cmd_payload_start(&w);
    pcm_output(&w, PAD_AR_IID_PLAY_DEC, f, INTERLEAVED);
    pcm_output(&w, PAD_AR_IID_PLAY_CNV, f, DEINTERLEAVED_UNPACKED);
    cmd_payload_end(&w, cmd);
    return finish(&w);
}

uint32_t pad_ar_config_playback_shmem(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, const PadArFormat *f)
{
    W w;
    begin(&w, out, capacity, port, PAD_AR_IID_PLAY_SHMEM, token, PAD_AR_OP_SET_CFG);
    const uint32_t cmd = cmd_payload_start(&w);
    const uint32_t at = param_begin(&w, PAD_AR_IID_PLAY_SHMEM, PARAM_MEDIA_FORMAT);
    const uint32_t body = align8(12u + 16u + f->channels);
    put32(&w, 1);
    put32(&w, MEDIA_PCM);
    put32(&w, body + PARAM_HEADER - 12u);
    put32(&w, f->rate);
    put16(&w, f->bits);
    put16(&w, 1);
    put16(&w, f->bits);
    put16(&w, f->bits - 1u);
    put16(&w, 1);
    put16(&w, f->channels);
    channel_map(&w, f->channels);
    param_end(&w, at);
    cmd_payload_end(&w, cmd);
    return finish(&w);
}

uint32_t pad_ar_graph_command(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint32_t opcode, uint32_t sg)
{
    W w;
    begin(&w, out, capacity, port, PAD_AR_APM_IID, token, opcode);
    const uint32_t cmd = cmd_payload_start(&w);
    const uint32_t at = param_begin(&w, PAD_AR_APM_IID, PARAM_SG_LIST);
    put32(&w, 1);
    put32(&w, sg);
    param_end(&w, at);
    cmd_payload_end(&w, cmd);
    return finish(&w);
}

uint32_t pad_ar_map(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint64_t address, uint32_t bytes)
{
    W w;
    begin(&w, out, capacity, port, PAD_AR_APM_IID, token, PAD_AR_OP_MEM_MAP);
    put16(&w, 3);
    put16(&w, 1);
    put32(&w, 0);
    put32(&w, (uint32_t)address);
    put32(&w, (uint32_t)(address >> 32));
    put32(&w, (bytes + 4095u) & ~4095u);
    pad_to(&w, w.n + CMD_HEADER);
    return finish(&w);
}

uint32_t pad_ar_unmap(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint32_t handle)
{
    W w;
    begin(&w, out, capacity, port, PAD_AR_APM_IID, token, PAD_AR_OP_MEM_UNMAP);
    put32(&w, handle);
    pad_to(&w, w.n + CMD_HEADER);
    return finish(&w);
}

uint32_t pad_ar_write(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint64_t address, uint32_t handle, uint32_t bytes)
{
    W w;
    begin(&w, out, capacity, port, PAD_AR_IID_PLAY_SHMEM, token, PAD_AR_OP_WRITE);
    put32(&w, (uint32_t)address);
    put32(&w, (uint32_t)(address >> 32));
    put32(&w, handle);
    put32(&w, bytes);
    put32(&w, 0); put32(&w, 0); put32(&w, 0);
    put32(&w, 0); put32(&w, 0); put32(&w, 0); put32(&w, 0);
    return finish(&w);
}

int pad_ar_parse(const uint8_t *in, uint32_t length, PadArAnswer *a)
{
    GprPacket p;
    for (unsigned i = 0; i < sizeof(*a); ++i) ((uint8_t *)a)[i] = 0;
    if (gpr_decode(in, length, &p) != GprOk) return PadArBad;
    a->opcode = p.opcode;
    a->token = p.token;
    a->src_port = p.src_port;
    const uint8_t *d = p.payload;
    switch (p.opcode) {
    case GPR_OP_BASIC_RESULT:
        if (p.payload_bytes < 8) return PadArBad;
        a->result_opcode = le32(d);
        a->status = le32(d + 4);
        return PadArBasicResult;
    case GPR_OP_APM_SPF_STATE:
        if (p.payload_bytes < 4) return PadArBad;
        a->status = le32(d);
        return PadArFrameworkState;
    case PAD_AR_OP_MEM_MAP_DONE:
        if (p.payload_bytes < 4) return PadArBad;
        a->handle = le32(d);
        return PadArMapped;
    case PAD_AR_OP_WRITE_DONE:
        if (p.payload_bytes < 16) return PadArBad;
        a->address = (uint64_t)le32(d) | ((uint64_t)le32(d + 4) << 32);
        a->handle = le32(d + 8);
        a->status = le32(d + 12);
        return PadArWriteDone;
    default:
        return PadArUnknown;
    }
}
