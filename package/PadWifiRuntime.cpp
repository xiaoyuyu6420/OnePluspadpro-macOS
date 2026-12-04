// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSharedPtr.h>
#include <kern/thread.h>
#include <kern/cpu_data.h>
#include <kern/task.h>
#include <pexpert/pexpert.h>
#include <sys/kern_control.h>
#include <sys/kern_control_private.h>
#include <sys/kpi_mbuf.h>
#include <sys/errno.h>
#include <stdarg.h>
#include "nw_abi.h"
#include "nw_control_endpoint.h"
#include "WifiFirmware.h"

extern "C" uint8_t *native_ufs_extra_va;
extern "C" volatile uint32_t native_ufs_extra_iova, native_ufs_extra_bytes;
extern "C" int native_ufs_extra_fault(uint32_t *);
extern "C" void native_wifi_logf(int, const char *, ...);
extern "C" void sheng_wifi_net_start(const uint8_t *);
extern "C" void sheng_wifi_wake(void);

namespace {
volatile uint32_t *gCfg;
volatile uint32_t *bootRegs;
unsigned bhiOffset;
unsigned runtimeStage, logGeneration;
unsigned wakePending, wakeSignals, idlePolls, activePolls;
unsigned linkedShortTimeouts, linkedLongTimeouts;
unsigned dhcpRequests, dhcpRenewRequests, dhcpAcks, dhcpNaks;
uint64_t dhcpLastRenewMs, dhcpLastAckMs, inputAccounted;
unsigned inputHanded, inputStalls;
unsigned apiRequests[2], apiScans, apiAccepted, apiRejected;
unsigned countryGetsOk, countryGetsFailed, countryGetLength;
int apiJoinError;
int runtimeResult;
char startupMessage[144];
struct BootMessage { unsigned seq; char line[128]; };
BootMessage bootMessages[32]{};
unsigned bootCount, nextMessage = 1;
#include "PadAth12kCallbacks.inc"

void pLog(int level, const char *line) {
    const bool startup = __atomic_load_n(&runtimeStage, __ATOMIC_RELAXED) < 4 || nw_wifi_stats.stage < 4;
    const bool joinProgress = !strncmp(line, "wifi-net: auto join ", sizeof("wifi-net: auto join ") - 1) ||
        !strncmp(line, "wifi-net: no Ethernet controller", sizeof("wifi-net: no Ethernet controller") - 1);
    if (level <= 6 && (startup || joinProgress)) {
        // Record startup diagnostics before the station can be given a network.
        __atomic_add_fetch(&logGeneration, 1u, __ATOMIC_ACQ_REL);
        strlcpy(startupMessage, line, sizeof(startupMessage));
        __atomic_add_fetch(&logGeneration, 1u, __ATOMIC_RELEASE);
        if (joinProgress || level <= 4 || !strncmp(line, "wifi: Data firmware", 19) || !strncmp(line, "chip_id", 7) ||
            !strncmp(line, "qmi ", 4) || !strncmp(line, "firmware", 8)) {
            const unsigned seq = __atomic_add_fetch(&bootCount, 1u, __ATOMIC_RELAXED);
            auto &record = bootMessages[(seq - 1) % 32];
            __atomic_store_n(&record.seq, 0u, __ATOMIC_RELEASE);
            strlcpy(record.line, line, sizeof(record.line));
            if (char *end = strchr(record.line, '\n')) *end = 0;
            __atomic_store_n(&record.seq, seq, __ATOMIC_RELEASE);
        }
    }
}
void setStage(unsigned stage) { __atomic_store_n(&runtimeStage, stage, __ATOMIC_RELEASE); }

unsigned waitForRadio(unsigned maxMs) {
    const unsigned ms = nw_wifi_wait_ms(maxMs);
    if (!ms || __atomic_exchange_n(&wakePending, 0u, __ATOMIC_ACQUIRE)) return 0;
    if (assert_wait_timeout(event_t(&wakePending), THREAD_UNINT, ms, NSEC_PER_MSEC) != THREAD_WAITING) return 0;
    if (__atomic_exchange_n(&wakePending, 0u, __ATOMIC_ACQUIRE)) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return 0;
    }
    return thread_block(THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT ? ms : 0;
}
}
extern "C" void opd2404_wifi_dhcp(bool out, unsigned type, bool hasAddress) {
    if (out && type == 3) {
        __atomic_add_fetch(&dhcpRequests, 1u, __ATOMIC_RELAXED);
        if (hasAddress) {
            __atomic_store_n(&dhcpLastRenewMs, pNow(), __ATOMIC_RELAXED);
            __atomic_add_fetch(&dhcpRenewRequests, 1u, __ATOMIC_RELAXED);
        }
    } else if (!out && (type == 5 || type == 6)) {
        if (type == 5) __atomic_store_n(&dhcpLastAckMs, pNow(), __ATOMIC_RELAXED);
        __atomic_add_fetch(type == 5 ? &dhcpAcks : &dhcpNaks, 1u, __ATOMIC_RELAXED);
    }
}
extern "C" void opd2404_wifi_input_progress(unsigned handed, uint64_t accounted, bool beginStall) {
    __atomic_store_n(&inputHanded, handed, __ATOMIC_RELAXED);
    __atomic_store_n(&inputAccounted, accounted, __ATOMIC_RELAXED);
    if (beginStall) __atomic_add_fetch(&inputStalls, 1u, __ATOMIC_RELAXED);
}
extern "C" void native_wifi_logf(int level, const char *fmt, ...) {
    char line[160];
    va_list args; va_start(args, fmt); vsnprintf(line, sizeof(line), fmt, args); va_end(args);
    pLog(level, line);
}
extern "C" void sheng_wifi_wake(void) {
    if (!__atomic_exchange_n(&wakePending, 1u, __ATOMIC_RELEASE)) {
        __atomic_add_fetch(&wakeSignals, 1u, __ATOMIC_RELAXED);
        thread_wakeup(event_t(&wakePending));
    }
}
extern "C" void opd2404_wifi_country_get(unsigned length, int error) {
    __atomic_store_n(&countryGetLength, length, __ATOMIC_RELAXED);
    __atomic_add_fetch(error ? &countryGetsFailed : &countryGetsOk, 1u, __ATOMIC_RELAXED);
}
extern "C" void opd2404_wifi_request_observed(bool userClient, bool scan, bool join, int error) {
    __atomic_add_fetch(&apiRequests[userClient ? 1 : 0], 1u, __ATOMIC_RELAXED);
    if (scan) __atomic_add_fetch(&apiScans, 1u, __ATOMIC_RELAXED);
    if (join) {
        __atomic_store_n(&apiJoinError, error, __ATOMIC_RELAXED);
        __atomic_add_fetch(error ? &apiRejected : &apiAccepted, 1u, __ATOMIC_RELAXED);
    }
}
extern "C" int sheng_wifi_file(const char *name, const uint8_t **data, size_t *size) {
    return pFwGet(name, data, size);
}
extern "C" unsigned opd2404_wifi_report(char *text, size_t room) {
    const unsigned stage = __atomic_load_n(&runtimeStage, __ATOMIC_ACQUIRE);
    if (!stage) return 0;
    char message[sizeof(startupMessage)]{};
    unsigned before = __atomic_load_n(&logGeneration, __ATOMIC_ACQUIRE);
    if (!(before & 1)) memcpy(message, startupMessage, sizeof(message));
    if (before != __atomic_load_n(&logGeneration, __ATOMIC_ACQUIRE)) message[0] = 0;
    nw_wifi_status station{};
    nw_control_stats control{};
    if (stage >= 4) nw_wifi_status_get(&station);
    if (stage >= 4) nw_wifi_control_stats_get(&control);
    uint32_t fault[10]{}, ee = 0, bhi = 0;
    if (stage >= 3) {
        native_ufs_extra_fault(fault);
        ee = bootRegs[(bhiOffset + 0x28) / 4];
        bhi = bootRegs[(bhiOffset + 0x2c) / 4];
    }
    const int n = snprintf(text, room,
        "OPD2404 ath12k: stage=%u start=%d driver=%u err=%d scans=%u bss=%u frames=%u station=%u dma_kib=%u fail=%u ee=%x bhi=%x gfsr=%x fsr=%x far=%x:%08x control=%llu:%llu result=%d freq=%u dispatch=%llu:%llu op=%u:%u"
        " ioctl=%u userclient=%u api_scans=%u assoc_ok=%u assoc_err=%u assoc_errno=%d wakes=%u idle_polls=%u active_polls=%u country_ok=%u country_err=%u country_len=%u"
        " linked_short=%u linked_long=%u dhcp_request=%u dhcp_renew_rebind=%u dhcp_ack=%u dhcp_nak=%u"
        " last_renew_ms=%llu last_ack_ms=%llu input_handed=%u input_accounted=%llu input_stalls=%u\n"
        "OPD2404 ath12k startup: %s\n", stage, runtimeResult, nw_wifi_stats.stage, nw_wifi_stats.last_err,
        nw_wifi_stats.scans, nw_wifi_stats.bss_seen, nw_wifi_stats.frames, station.state,
        unsigned(gArena.peak / 1024), gArena.failures, ee, bhi, fault[0], fault[2], fault[4], fault[3],
        (unsigned long long)control.connections, (unsigned long long)control.active_session, station.result, station.freq_mhz,
        (unsigned long long)control.dispatched, (unsigned long long)control.accepted, control.last_operation, control.last_status,
        __atomic_load_n(&apiRequests[0], __ATOMIC_RELAXED), __atomic_load_n(&apiRequests[1], __ATOMIC_RELAXED),
        __atomic_load_n(&apiScans, __ATOMIC_RELAXED), __atomic_load_n(&apiAccepted, __ATOMIC_RELAXED),
        __atomic_load_n(&apiRejected, __ATOMIC_RELAXED), __atomic_load_n(&apiJoinError, __ATOMIC_RELAXED),
        __atomic_load_n(&wakeSignals, __ATOMIC_RELAXED), __atomic_load_n(&idlePolls, __ATOMIC_RELAXED),
        __atomic_load_n(&activePolls, __ATOMIC_RELAXED), __atomic_load_n(&countryGetsOk, __ATOMIC_RELAXED),
        __atomic_load_n(&countryGetsFailed, __ATOMIC_RELAXED), __atomic_load_n(&countryGetLength, __ATOMIC_RELAXED),
        __atomic_load_n(&linkedShortTimeouts, __ATOMIC_RELAXED), __atomic_load_n(&linkedLongTimeouts, __ATOMIC_RELAXED),
        __atomic_load_n(&dhcpRequests, __ATOMIC_RELAXED), __atomic_load_n(&dhcpRenewRequests, __ATOMIC_RELAXED),
        __atomic_load_n(&dhcpAcks, __ATOMIC_RELAXED), __atomic_load_n(&dhcpNaks, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&dhcpLastRenewMs, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&dhcpLastAckMs, __ATOMIC_RELAXED),
        __atomic_load_n(&inputHanded, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&inputAccounted, __ATOMIC_RELAXED),
        __atomic_load_n(&inputStalls, __ATOMIC_RELAXED), message);
    if (n <= 0 || size_t(n) >= room) return 0;
    unsigned used = n;
    const unsigned count = __atomic_load_n(&bootCount, __ATOMIC_ACQUIRE);
    if (count >= 32 && nextMessage <= count - 32) nextMessage = count - 31;
    for (unsigned i = 0; nextMessage <= count && i < 4; ++i) {
        const auto &record = bootMessages[(nextMessage - 1) % 32];
        if (__atomic_load_n(&record.seq, __ATOMIC_ACQUIRE) != nextMessage) break;
        char copy[sizeof(record.line)]; memcpy(copy, record.line, sizeof(copy)); copy[sizeof(copy) - 1] = 0;
        if (__atomic_load_n(&record.seq, __ATOMIC_ACQUIRE) != nextMessage) break;
        const int bytes = snprintf(text + used, room - used, "OPD2404 radio log %u %s\n", nextMessage, copy);
        if (bytes <= 0 || size_t(bytes) >= room - used) break;
        used += bytes; ++nextMessage;
    }
    return used;
}
extern "C" void opd2404_wifi_start() {
    setStage(1);
    auto map = [](uint32_t address, unsigned bytes) -> IOMemoryMap * {
        auto *region = IODeviceMemory::withRange(address, bytes);
        auto *mapping = region ? region->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(region); return mapping;
    };
    OSSharedPtr<IOMemoryMap> config(map(0x60100000, 0x1000), OSNoRetain);
    OSSharedPtr<IOMemoryMap> bar(map(0x60400000, 0x200000), OSNoRetain);
    if (!config || !bar || !arenaInit()) return;
    gCfg = reinterpret_cast<volatile uint32_t *>(config->getVirtualAddress());
    if (gCfg[0] != 0x110717cb || (gCfg[4] & ~15u) != 0x60400000 || (gCfg[1] & 6) != 2 || !findCaps()) return;
    publishMac();
    const uint8_t *image = nullptr; size_t bytes = 0;
    setStage(2);
    for (unsigned attempts = 0; attempts < 180 && pFwGet("amss.bin", &image, &bytes); ++attempts) IOSleep(500);
    if (!image || !bytes) return;
    auto *registers = reinterpret_cast<volatile uint32_t *>(bar->getVirtualAddress());
    bhiOffset = registers[0x28 / 4];
    if (!bhiOffset || (bhiOffset & 3) || bhiOffset > 0x200000 - 0x40) return;
    bar->retain(); // Boot-lifetime BHI readback also covers a failed driver start.
    bootRegs = registers;
    // Stage 18 of board bring-up owns a 128 MiB stage-1 DMA window. All MSI
    // writes land in the reserved first page while the driver polls its rings.
    gCfg[1] = (gCfg[1] & 0xffff) | 6;
    __asm__ volatile("dsb sy" ::: "memory");
    if ((gCfg[1] & 6) != 6) return;
    static const lx_platform platform = {pNow, pSleep, pPoll, pLog, pHalt, hAlloc, hFree, pDmaAlloc,
        pDmaFree, pDmaMap, pDmaSync, pFwGet, pNowNs, pBootNs, pBusyDelayUs, _disable_preemption, _enable_preemption};
    static nw_board board{};
    board.bar = reinterpret_cast<void *>(bar->getVirtualAddress());
    board.bar_len = 0x200000; board.device_id = 0x1107; board.msi_cap = gMsiCap; board.irq_base = 1000;
    board.cfg_read = pCfgRead; board.cfg_write = pCfgWrite; board.msi_target = pMsiTarget;
    nw_wifi_set_platform(&platform);
    setStage(3);
    // cfg80211 binds its nl80211 dispatch during nw_wifi_start. The
    // Darwin control endpoint must already provide its send callback.
    runtimeResult = controlStart();
    if (runtimeResult) native_wifi_logf(3, "wifi: control endpoint registration failed: %d", runtimeResult);
    else runtimeResult = nw_wifi_start(&platform, &board);
    if (runtimeResult) { gCfg[1] = (gCfg[1] & 0xffff) & ~4u; return; }
    setStage(4);
    nw_wifi_irq_mode(0);
    bool published = false;
    uint64_t quietSince = 0;
    uint32_t quietState = UINT32_MAX;
    unsigned lastWake = 0;
    for (;;) {
        const int busy = nw_wifi_step();
        if (!published && nw_wifi_stats.stage >= 4) {
            nw_wifi_status st{}; nw_wifi_status_get(&st);
            sheng_wifi_net_start(st.mac);
            nw_wifi_scan(nullptr, 0);
            published = true;
        }
        if (busy) {
            quietSince = 0;
            thread_yield_to_preemption();
        } else {
            nw_wifi_status station{};
            if (published) nw_wifi_status_get(&station);
            const bool idle = published && (station.state == NW_STA_IDLE || station.state == NW_STA_OFF);
            const bool linked = published && station.state == NW_STA_UP;
            unsigned maxMs = idle ? 4 : 1;
            if (linked || idle) {
                const unsigned wake = __atomic_load_n(&wakeSignals, __ATOMIC_RELAXED);
                const uint64_t now = pNow();
                if (!quietSince || wake != lastWake || quietState != station.state) quietSince = now;
                lastWake = wake;
                quietState = station.state;
                // An unassociated station has no inbound IP traffic. Once
                // quiet, let scan/control work or its timer end the longer wait.
                // Preserve the receive latency of an associated station.
                if (idle && now - quietSince >= 128) maxMs = 16;
                if (linked && now - quietSince >= 32) maxMs = 4;
            } else {
                quietSince = 0;
            }
            __atomic_add_fetch(idle ? &idlePolls : &activePolls, 1u, __ATOMIC_RELAXED);
            const unsigned timedOut = waitForRadio(maxMs);
            if (linked && timedOut)
                __atomic_add_fetch(timedOut == 1 ? &linkedShortTimeouts : &linkedLongTimeouts, 1u, __ATOMIC_RELAXED);
        }
    }
}
