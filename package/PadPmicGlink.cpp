// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 PM8550 battery manager. PILDxe or the board's loader owns ADSP startup.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <libkern/c++/OSSharedPtr.h>
#include "QcomGlink.h"
#include "QcomScm.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#include "ShengGpr.h"
#include "PadBattery.h"

extern "C" {
void qcom_dwc3_vbus(int) __attribute__((weak_import));
void qcom_dwc3_orientation(int, uint32_t) __attribute__((weak_import));
uint32_t qcom_ucsi_start(uint8_t *) __attribute__((weak_import));
uint32_t qcom_ucsi_receive(const uint8_t *, uint32_t, uint8_t *) __attribute__((weak_import));
uint32_t qcom_ucsi_tick(uint8_t *) __attribute__((weak_import));
bool qcom_ucsi_polling(void) __attribute__((weak_import));
}

namespace {
constexpr uint32_t kSmemSize = 0x200000, kOwner = 32778, kUcsiOwner = 32779, kAltmodeOwner = 32780;
constexpr uint32_t kBatteryGet = 0x30, kUsbGet = 0x32;
constexpr uint32_t kUcsiBufMax = 560;
// qcom,intents for the stock adsp_apps channel is <0x200 0x14>.
constexpr unsigned audioIntentCount = 20, audioBufferBytes = GPR_MAX_PACKET * audioIntentCount;
struct Property { uint32_t op, id; };
// Order matches PadBatteryField. See oplus_hal_sm8450.h, BC_BATTERY_STATUS_GET/BC_USB_STATUS_GET.
constexpr Property properties[] = {{kUsbGet,0},{kBatteryGet,0},{kBatteryGet,2},{kBatteryGet,4},
    {kBatteryGet,7},{kBatteryGet,9},{kBatteryGet,14},{kBatteryGet,12},{kUsbGet,1},{kUsbGet,3},
    {kUsbGet,5},{kBatteryGet,17},{kUsbGet,4},{kBatteryGet,24},{kBatteryGet,1},{kBatteryGet,3},
    {kUsbGet,7},{kBatteryGet,16}};
static_assert(sizeof(properties) / sizeof(properties[0]) == FieldCount, "battery field count");
struct Session {
    QcomGlink link;
    uint8_t buffers[8 * 1024];
    uint8_t *audioBuffers;
    GprSpfProbe spf;
    uint64_t nextAudioAction, audioDeadline;
    PadBatteryReading reading;
    int cursor;
    int gaugeResult;
    bool waiting;
    bool changed;
    // UCSI + Altmode PAN state on PMIC_RTR_ADSP_APPS
    uint8_t ucsiTx[kUcsiBufMax];
    uint32_t ucsiTxLen;
    bool ucsiNeedStart;
    bool altmodeNeedEnable;
    bool altmodeNeedAck;
    uint32_t altmodeAckPort;
    uint64_t nextUcsiTick;
};
struct PowerTrace {
    unsigned cycles, up, rx, tx, published;
    unsigned audioUp;
    GprSpfProbe spf;
    int gaugeResult;
    PadBatteryReading reading;
};
PowerTrace trace;
IOLock *traceLock;
IOLock *glinkLock;
Session *activeSession;
QcomGlinkChannel *activeAudioChannel;
typedef void (*Opd2404AdspRxFn)(void *ctx, const uint8_t *data, uint32_t length);
Opd2404AdspRxFn audioRxCallback;
void *audioRxContext;
volatile unsigned audioActive;
unsigned started;
int step;
void phase(int value) { __atomic_store_n(&step, value, __ATOMIC_RELEASE); }

OSSharedPtr<IOMemoryMap> window(uint64_t address, size_t size) {
    OSSharedPtr<IOMemoryDescriptor> m(IOMemoryDescriptor::withPhysicalAddress(address, size, kIODirectionInOut), OSNoRetain);
    return OSSharedPtr<IOMemoryMap>(m ? m->map(kIOMapInhibitCache) : nullptr, OSNoRetain);
}

void kick(void *ctx) {
    *static_cast<volatile uint32_t *>(ctx) = qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP);
    __asm__ volatile("dsb sy" ::: "memory");
}
void state(void *ctx, QcomGlinkChannel *, int up) {
    auto *s = static_cast<Session *>(ctx);
    s->waiting = false; s->cursor = -2; s->gaugeResult = -1; s->changed = true; s->reading = {};
    s->ucsiTxLen = 0;
    s->ucsiNeedStart = (up != 0);
    s->altmodeNeedEnable = (up != 0);
    s->altmodeNeedAck = false;
    s->nextUcsiTick = 0;
}
// The official oplus_ap_init_adsp_gague sends this once when the service opens.
constexpr Property gaugeInit{0x31, 38};  // BATT_ADSP_GAUGE_INIT
void receive(void *ctx, QcomGlinkChannel *, const uint8_t *data, uint32_t bytes) {
    auto *s = static_cast<Session *>(ctx);
    uint32_t header[3];
    if (bytes < sizeof(header)) return;
    memcpy(header, data, sizeof(header));
    if (header[0] == kUcsiOwner) {
        if (qcom_ucsi_receive) {
            const uint32_t n = qcom_ucsi_receive(data, bytes, s->ucsiTx);
            if (n && n <= sizeof(s->ucsiTx)) s->ucsiTxLen = n;
        }
        return;
    }
    if (header[0] == kAltmodeOwner) {
        const uint32_t op = header[2] & 0xffu;
        if (op == 0x16u && bytes >= 16) { // USBC_NOTIFY_IND (SM8550/SM8650)
            const uint8_t portIdx = data[12];
            const uint8_t ori = data[13];
            const uint8_t mux = data[14];
            if (qcom_dwc3_orientation) qcom_dwc3_orientation(ori <= 1 ? static_cast<int>(ori) : -1, mux);
            s->altmodeAckPort = portIdx;
            s->altmodeNeedAck = true;
        } else if (op == 0x13u && bytes >= 16) { // USBC_SC8180X_NOTIFY_IND fallback
            uint32_t notif = 0;
            memcpy(&notif, data + 12, 4);
            const uint8_t portIdx = static_cast<uint8_t>(notif & 0xffu);
            const uint8_t ori = static_cast<uint8_t>((notif >> 8) & 0xffu);
            const uint8_t mux = static_cast<uint8_t>((notif >> 16) & 0xffu);
            if (qcom_dwc3_orientation) qcom_dwc3_orientation(ori <= 1 ? static_cast<int>(ori) : -1, mux);
            s->altmodeAckPort = portIdx;
            s->altmodeNeedAck = true;
        }
        return;
    }
    if (header[0] != kOwner) return;
    if (header[2] == 0x07 && header[1] == 2 && bytes == 16) { // BC_NOTIFY_IND
        s->changed = true;
        return;
    }
    if (s->cursor == -2) {
        if (s->waiting && header[2] == 0x04) {
            s->waiting = false;
            ++s->cursor;
        }
        return;
    }
    uint32_t msg[6];
    if (bytes != sizeof(msg) || !s->waiting || s->cursor >= FieldCount) return;
    memcpy(msg, data, sizeof(msg));
    const auto &p = s->cursor < 0 ? gaugeInit : properties[s->cursor];
    if (msg[0] != kOwner || msg[1] != 1 || msg[2] != p.op || msg[3] != p.id) return;
    if (s->cursor < 0) {
        s->gaugeResult = static_cast<int>(msg[5]);
    } else if (msg[5] == 0) {
        s->reading.value[s->cursor] = static_cast<int32_t>(msg[4]);
        s->reading.valid |= 1u << s->cursor;
    }
    ++s->cursor;
    s->waiting = false;
}

void audioState(void *ctx, QcomGlinkChannel *, int up) {
    auto *s = static_cast<Session *>(ctx);
    const uint32_t lastToken = s->spf.token;
    gpr_spf_init(&s->spf, 0x2001, 3);
    s->spf.token = lastToken;
    s->nextAudioAction = 0;
    if (up) clock_interval_to_deadline(15000, kMillisecondScale, &s->audioDeadline);
}

void audioReceive(void *ctx, QcomGlinkChannel *, const uint8_t *data, uint32_t length) {
    auto *s = static_cast<Session *>(ctx);
    auto *cb = __atomic_load_n(&audioRxCallback, __ATOMIC_ACQUIRE);
    if (cb) cb(__atomic_load_n(&audioRxContext, __ATOMIC_RELAXED), data, length);
    GprPacket packet{};
    if (gpr_decode(data, length, &packet) != GprOk || packet.dst_domain != GPR_DOMAIN_APPS ||
        packet.src_port != GPR_PORT_APM) return;
    if (gpr_spf_receive(&s->spf, data, length) != SpfIgnored)
        clock_interval_to_deadline(500, kMillisecondScale, &s->nextAudioAction);
}

void queryAudio(Session *s, QcomGlinkChannel *channel, uint64_t now) {
    if (!channel || !channel->up || now < s->nextAudioAction ||
        s->spf.state == SpfReady || s->spf.state == SpfGaveUp) return;
    if (s->spf.state == SpfWaiting) {
        gpr_spf_timeout(&s->spf);
        clock_interval_to_deadline(500, kMillisecondScale, &s->nextAudioAction);
        return;
    }
    if (now >= s->audioDeadline) {
        s->spf.state = SpfGaveUp;
        return;
    }
    uint8_t request[GPR_HEADER_BYTES];
    auto next = s->spf;
    const uint32_t bytes = gpr_spf_next(&next, request);
    const bool sent = bytes && qcom_glink_send(&s->link, channel, request, bytes) == QcomGlinkOk;
    if (sent) s->spf = next;
    clock_interval_to_deadline(sent ? 1500 : 250, kMillisecondScale, &s->nextAudioAction);
}

int run(Session *s) {
    auto memory = window(0x81d00000, kSmemSize);
    auto ipcc = window(0x406000, 0x1000);
    auto mutex = window(0x1f43000, 0x1000);
    if (!memory || !ipcc || !mutex) return -1;
    QcomSmem smem{reinterpret_cast<volatile uint8_t *>(memory->getVirtualAddress()), kSmemSize};
    QcomSmemPartition part{};
    if (qcom_smem_partition(&smem, 0, 2, &part) != 0) return -2;
    auto item = [&](uint16_t id, uint32_t &size) -> volatile uint8_t * {
        uint32_t at = 0;
        if (qcom_smem_find(&smem, &part, id, &at, &size) || at & 3 ||
            at > kSmemSize || size > kSmemSize - at) return nullptr;
        return smem.base + at;
    };
    phase(2);
    auto *lock = reinterpret_cast<volatile uint32_t *>(mutex->getVirtualAddress());
    bool locked = false;
    for (unsigned n = 0; n < 1000; ++n) {
        *lock = 1;
        __asm__ volatile("dsb sy" ::: "memory");
        if (*lock == 1) { locked = true; break; }
        IODelay(10);
    }
    if (!locked) return -4;
    int outRc = qcom_smem_alloc(&smem, &part, 429, QCOM_SMP2P_ITEM_BYTES);
    int descRc = qcom_smem_alloc(&smem, &part, 478, 32);
    int txRc = qcom_smem_alloc(&smem, &part, 479, 16384);
    __asm__ volatile("dsb sy" ::: "memory");
    *lock = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    if ((outRc && outRc != QcomSmemExists) || (descRc && descRc != QcomSmemExists) || (txRc && txRc != QcomSmemExists)) return -5;
    uint32_t descSize = 0, txSize = 0;
    auto *d = reinterpret_cast<volatile uint32_t *>(item(478, descSize));
    auto *tx = item(479, txSize);
    if (!d || descSize != 32 || !tx || txSize != 16384) return -6;
    // Linux initializes the AP side first. The DSP may only create its FIFO
    // after the AP has signaled VERSION and published its SMP2P state.
    uint32_t outSize, rxSize;
    auto *out = reinterpret_cast<volatile uint32_t *>(item(429, outSize));
    if (!out || outSize < QCOM_SMP2P_ITEM_BYTES) return -13;
    if (d[0] || d[1] || d[2] || (d[3] & 7)) return -7;
    auto *send = reinterpret_cast<volatile uint32_t *>(ipcc->getVirtualAddress() + QCOM_IPCC_SEND);
    QcomSmp2p peer{};
    if (outRc == QcomSmemOk) {
        qcom_smp2p_init_out(&peer, out, 0, 2);
        qcom_smp2p_add_entry(&peer, "master-kernel");
    } else {
        if (qcom_smp2p_check_in(out, 2, 0)) return -14;
        peer.out = out;
        peer.remote_pid = 2;
    }
    *send = qcom_ipcc_id(3, QCOM_IPCC_SIGNAL_SMP2P);
    __asm__ volatile("dsb sy" ::: "memory");
    qcom_glink_init(&s->link, {&d[1], &d[0], tx, txSize}, {&d[3], &d[2], nullptr, 0},
                    kick, const_cast<uint32_t *>(send));
    const QcomGlinkClient client{state, receive};
    auto *channel = qcom_glink_channel(&s->link, "PMIC_RTR_ADSP_APPS", 1024, 8, s->buffers, &client, s, 0);
    if (!channel) return -8;
    const QcomGlinkClient audioClient{audioState, audioReceive};
    auto *audio = qcom_glink_channel(&s->link, "adsp_apps", GPR_MAX_PACKET, audioIntentCount, s->audioBuffers, &audioClient, s, 0);
    IOLockLock(glinkLock);
    activeSession = s;
    activeAudioChannel = audio;
    IOLockUnlock(glinkLock);
    phase(3);
    uint64_t deadline = 0, nextPoll = 0, earliestChangePoll = 0;
    for (;;) {
        if (!peer.in) {
            uint32_t n;
            auto *in = reinterpret_cast<volatile uint32_t *>(item(443, n));
            if (in && n >= QCOM_SMP2P_ITEM_BYTES) peer.in = in;
        }
        uint32_t value, changed;
        if (qcom_smp2p_service(&peer, "slave-kernel", &value, &changed)) {
            *send = qcom_ipcc_id(3, QCOM_IPCC_SIGNAL_SMP2P);
            __asm__ volatile("dsb sy" ::: "memory");
        }
        if (value & 1) {
            IOLockLock(glinkLock);
            activeSession = nullptr;
            activeAudioChannel = nullptr;
            IOLockUnlock(glinkLock);
            return -15;
        }
        IOLockLock(glinkLock);
        if (!s->link.rx.data) {
            if (auto *rx = item(480, rxSize)) {
                if (rxSize < 64 || rxSize > part.size || (rxSize & 7) || d[3] >= rxSize) {
                    activeSession = nullptr;
                    activeAudioChannel = nullptr;
                    IOLockUnlock(glinkLock);
                    return -3;
                }
                qcom_glink_set_rx(&s->link, rx, rxSize);
            }
        }
        if (qcom_glink_poll(&s->link) < 0) {
            activeSession = nullptr;
            activeAudioChannel = nullptr;
            IOLockUnlock(glinkLock);
            return -9;
        }
        const uint64_t now = mach_absolute_time();
        if (s->changed && now >= earliestChangePoll) {
            s->changed = false;
            nextPoll = 0;
        }
        if (channel->up) {
            if (s->ucsiNeedStart && qcom_ucsi_start && !s->ucsiTxLen) {
                const uint32_t n = qcom_ucsi_start(s->ucsiTx);
                if (n && n <= sizeof(s->ucsiTx)) s->ucsiTxLen = n;
                s->ucsiNeedStart = false;
            }
            if (s->ucsiTxLen) {
                if (qcom_glink_send(&s->link, channel, s->ucsiTx, s->ucsiTxLen) == QcomGlinkOk) {
                    s->ucsiTxLen = 0;
                }
            } else if (qcom_ucsi_polling && qcom_ucsi_tick && qcom_ucsi_polling() && now >= s->nextUcsiTick) {
                const uint32_t n = qcom_ucsi_tick(s->ucsiTx);
                if (n && n <= sizeof(s->ucsiTx) &&
                    qcom_glink_send(&s->link, channel, s->ucsiTx, n) != QcomGlinkOk) {
                    s->ucsiTxLen = n;
                }
                clock_interval_to_deadline(20, kMillisecondScale, &s->nextUcsiTick);
            }
            if (s->altmodeNeedEnable) {
                uint32_t req[6] = {kAltmodeOwner, 1u, 0x15u, 0x10u, 0u, 0u}; // ALTMODE_PAN_EN
                if (qcom_glink_send(&s->link, channel, req, sizeof(req)) == QcomGlinkOk) {
                    s->altmodeNeedEnable = false;
                }
            } else if (s->altmodeNeedAck) {
                uint32_t req[6] = {kAltmodeOwner, 1u, 0x15u, 0x11u, s->altmodeAckPort, 0u}; // ALTMODE_PAN_ACK
                if (qcom_glink_send(&s->link, channel, req, sizeof(req)) == QcomGlinkOk) {
                    s->altmodeNeedAck = false;
                }
            }
        }
        if (channel->up && now >= nextPoll) {
            if (s->waiting && now >= deadline) { s->waiting = false; ++s->cursor; }
            if (s->cursor == FieldCount) {
                if (qcom_dwc3_vbus && (s->reading.valid & (1u << Online))) {
                    qcom_dwc3_vbus(s->reading.value[Online]);
                }
                bool published = opd2404_battery_update(&s->reading);
                IOLockLock(traceLock);
                trace.reading = s->reading;
                trace.published = published;
                ++trace.cycles;
                IOLockUnlock(traceLock);
                s->reading = {}; s->cursor = 0;
                clock_interval_to_deadline(10000, kMillisecondScale, &nextPoll);
                clock_interval_to_deadline(1000, kMillisecondScale, &earliestChangePoll);
            } else if (!s->waiting) {
                uint32_t request[7] = {kOwner, 2, 0x04}; // BC_SET_NOTIFY_REQ
                unsigned bytes = sizeof(request);
                if (s->cursor != -2) {
                    const auto &p = s->cursor < 0 ? gaugeInit : properties[s->cursor];
                    request[1] = 1; request[2] = p.op; request[4] = p.id;
                    request[5] = s->cursor < 0 ? 1u : 0u;
                    bytes = 6 * sizeof(uint32_t);
                }
                if (!qcom_glink_send(&s->link, channel, request, bytes)) {
                    s->waiting = true;
                    clock_interval_to_deadline(1500, kMillisecondScale, &deadline);
                }
            }
        }
        queryAudio(s, audio, now);
        IOLockUnlock(glinkLock);
        IOLockLock(traceLock);
        trace.audioUp = audio && audio->up;
        trace.spf = s->spf;
        trace.gaugeResult = s->gaugeResult;
        trace.up = channel->up; trace.rx = s->link.rx_messages; trace.tx = s->link.tx_messages;
        IOLockUnlock(traceLock);
        const bool fastAudio = __atomic_load_n(&audioActive, __ATOMIC_ACQUIRE) != 0;
        const bool fastUcsi = channel->up && (s->ucsiTxLen != 0 || (qcom_ucsi_polling && qcom_ucsi_polling()));
        IOSleep(fastAudio ? 2 : ((channel->up && now >= nextPoll) || fastUcsi ? 10 : 100));
    }
}

extern "C" void opd2404_adsp_audio_attach(Opd2404AdspRxFn rx, void *ctx) {
    __atomic_store_n(&audioRxContext, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&audioRxCallback, rx, __ATOMIC_RELEASE);
}

extern "C" void opd2404_adsp_audio_set_active(bool active) {
    __atomic_store_n(&audioActive, active ? 1u : 0u, __ATOMIC_RELEASE);
}

extern "C" bool opd2404_adsp_audio_is_ready(void) {
    if (__atomic_load_n(&step, __ATOMIC_ACQUIRE) != 3 || !traceLock) return false;
    IOLockLock(traceLock);
    const bool ready = trace.audioUp && trace.spf.state == SpfReady;
    IOLockUnlock(traceLock);
    return ready;
}

extern "C" int opd2404_adsp_audio_send(const void *data, uint32_t length) {
    if (!glinkLock || !data || !length) return -1;
    IOLockLock(glinkLock);
    int rc = -2;
    if (activeSession && activeAudioChannel && activeAudioChannel->up) {
        rc = qcom_glink_send(&activeSession->link, activeAudioChannel, data, length) == QcomGlinkOk ? 0 : -3;
    }
    IOLockUnlock(glinkLock);
    return rc;
}

extern "C" unsigned opd2404_audio_report(char *out, size_t room) {
    const int stage = __atomic_load_n(&step, __ATOMIC_ACQUIRE);
    if (!stage || stage == -11) return 0;
    IOLockLock(traceLock);
    const auto spf = trace.spf;
    const unsigned up = trace.audioUp;
    IOLockUnlock(traceLock);
    const int n = snprintf(out, room, "glink=%d channel=%u ready=%u state=%u queries=%u replies=%u errors=%u timeouts=%u dsp_status=%u\n",
        stage, up, stage == 3 && up && spf.state == SpfReady ? 1u : 0u,
        spf.state, spf.queries, spf.answers, spf.errors, spf.timeouts, spf.last_status);
    return n > 0 && size_t(n) < room ? unsigned(n) : 0;
}
void worker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "caihong-pmic-glink");
    auto *session = IONewZero(Session, 1);
    if (session) session->audioBuffers = IONewZero(uint8_t, audioBufferBytes);
    phase(session ? run(session) : -10);
    if (session) {
        if (session->audioBuffers) IODelete(session->audioBuffers, uint8_t, audioBufferBytes);
        IODelete(session, Session, 1);
    }
    thread_terminate(current_thread());
}
}

extern "C" void opd2404_charger_start() {
    unsigned initial = 0;
    if (!__atomic_compare_exchange_n(&started, &initial, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    traceLock = IOLockAlloc();
    glinkLock = IOLockAlloc();
    if (!traceLock || !glinkLock) { phase(-11); return; }
    opd2404_smc_publish();
    phase(1);
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else phase(-12);
}

extern "C" unsigned opd2404_pmic_report(char *out, size_t room) {
    int stage = __atomic_load_n(&step, __ATOMIC_ACQUIRE);
    if (!stage || stage == -11) return 0;
    IOLockLock(traceLock);
    auto t = trace;
    IOLockUnlock(traceLock);
    const auto &v = t.reading.value;
    int n = snprintf(out, room, "OPD2404 pmic: stage=%d up=%u rx=%u tx=%u cycles=%u valid=%x online=%d status=%d soc=%d batt_uv=%d batt_ua=%d uah=%d temp=%d usb_uv=%d usb_ua=%d icl_ua=%d max_ua=%d enabled=%d health=%d type=%d gauge=%d adapter=%d published=%u\n",
        stage,t.up,t.rx,t.tx,t.cycles,t.reading.valid,v[Online],v[Status],v[Capacity],
        v[Voltage],v[Current],v[Charge],v[Temperature],v[UsbVoltage],v[UsbCurrent],v[UsbLimit],v[UsbMax],v[ChargerEnabled],v[Health],v[ChargeType],t.gaugeResult,v[AdapterType],t.published);
    return n > 0 && static_cast<size_t>(n) < room ? static_cast<unsigned>(n) : 0;
}
