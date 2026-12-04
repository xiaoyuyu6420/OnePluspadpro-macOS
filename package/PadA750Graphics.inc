// SPDX-License-Identifier: BSD-2-Clause-Patent
#if defined(XNU_PAD_A750_GRAPHICS)
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoTimer.h"
#include "NativeAdrenoABI.h"
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>

extern "C" IOReturn native_adreno_publish(NativeAdrenoVm *, NativeAdrenoSubmit *, NativeAdrenoRing *,
    const NativeAdrenoRingClock *, const NativeAdrenoTimer *, const NativeAdrenoAbiDeviceInfo *, uint32_t, uint32_t);
extern "C" void native_adreno_set_restart(NativeAdrenoRestart, void *);
extern "C" void native_adreno_gpu_interrupt(uint32_t);
extern "C" uint32_t native_adreno_publish_stats(uint32_t *);
extern "C" bool native_adreno_fences(uint32_t *, uint32_t *);
extern "C" bool native_adreno_fences_detail(uint32_t *, uint32_t *, uint32_t *);
extern "C" void padA750AcceleratorInit() __asm__("__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp");
extern "C" IOService *native_adreno_accelerator_allocate();
extern "C" void opd2404_prepare_read_worker();
extern "C" unsigned native_adreno_accelerator_instance_size();
extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" volatile uint32_t native_adreno_wc_enabled;
extern "C" volatile uint32_t native_adreno_cp_aperture[4], native_adreno_table_switches[8], native_adreno_cp_check[6];
extern "C" { volatile uint32_t native_gpu_dcvs[15]; }
extern "C" uint64_t opd2404_cache_ranges[4], opd2404_read_worker[2], opd2404_snooped_imports[3], opd2404_read_clean_bytes[2];
#ifdef XNU_PAD_A750_SCOPED_IMPORTS
extern "C" uint64_t opd2404_scoped_maintenance[4];
#endif
static bool padA750HfiHealthy();
static bool padSerializeGpuTiming(void *, void *, OSSerialize *);
static bool padSerializeFenceTiming(void *, void *, OSSerialize *);
static bool padSerializeGovernor(void *, void *, OSSerialize *);

static bool padSerializeCacheMaint(void *, void *, OSSerialize *serializer)
{
    uint64_t uptime = 0, maintNs = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &uptime);
    absolutetime_to_nanoseconds(__atomic_load_n(&opd2404_cache_ranges[3], __ATOMIC_RELAXED), &maintNs);
    const struct { const char *key; uint64_t value; } fields[] = {
        {"UptimeNS", uptime},
        {"MaintBytes", __atomic_load_n(&opd2404_cache_ranges[0], __ATOMIC_RELAXED)},
        {"MaintFragments", __atomic_load_n(&opd2404_cache_ranges[1], __ATOMIC_RELAXED)},
        {"MaintBatches", __atomic_load_n(&opd2404_cache_ranges[2], __ATOMIC_RELAXED)},
        {"MaintNS", maintNs},
        {"ReadWorkerBytes", __atomic_load_n(&opd2404_read_worker[0], __ATOMIC_RELAXED)},
        {"ReadWorkerCanceledBytes", __atomic_load_n(&opd2404_read_worker[1], __ATOMIC_RELAXED)},
        {"SnoopedImports", __atomic_load_n(&opd2404_snooped_imports[0], __ATOMIC_RELAXED)},
        {"SnoopedBytes", __atomic_load_n(&opd2404_snooped_imports[1], __ATOMIC_RELAXED)},
        {"ReadCleanRO", __atomic_load_n(&opd2404_read_clean_bytes[0], __ATOMIC_RELAXED)},
        {"ReadCleanRW", __atomic_load_n(&opd2404_read_clean_bytes[1], __ATOMIC_RELAXED)},
#ifdef XNU_PAD_A750_SCOPED_IMPORTS
        {"ScopedPublishCalls", __atomic_load_n(&opd2404_scoped_maintenance[0], __ATOMIC_RELAXED)},
        {"ScopedPublishSkipped", __atomic_load_n(&opd2404_scoped_maintenance[1], __ATOMIC_RELAXED)},
        {"ScopedAcquireCalls", __atomic_load_n(&opd2404_scoped_maintenance[2], __ATOMIC_RELAXED)},
        {"ScopedAcquireWrites", __atomic_load_n(&opd2404_scoped_maintenance[3], __ATOMIC_RELAXED)},
#else
        {"ScopedPublishCalls", 0},
        {"ScopedPublishSkipped", 0},
        {"ScopedAcquireCalls", 0},
        {"ScopedAcquireWrites", 0},
#endif
    };
    OSSharedPtr<OSDictionary> sample(OSDictionary::withCapacity(sizeof(fields) / sizeof(fields[0])), OSNoRetain);
    if (!sample) return false;
    for (const auto &field : fields) {
        OSSharedPtr<OSNumber> value(OSNumber::withNumber(field.value, 64), OSNoRetain);
        if (!value || !sample->setObject(field.key, value.get())) return false;
    }
    return sample->serialize(serializer);
}

static constexpr unsigned kPadA750GpuSpi = 332;
static bool padA750GraphicsLive;
static unsigned padA750GraphicsReady;
static char padA750GraphicsReport[190];
static NativeAdrenoSubmit padA750Submit;
static NativeAdrenoTimer padA750Timer;
#include "PadA750JobPhases.inc"
static OSSharedPtr<IOService> padA750Accelerator;
static NativeAdrenoAbiDeviceInfo padA750GraphicsInfo{
    0x43051401, 3u << 20, 0x1000000, 0x1fffffffff000, GpuClientVaStart,
    (1ull << 39) - GpuClientVaStart, 16, 6, 1, 4, NativeAdrenoDeviceClientIova, 0,
};

static void padA750GpuInterrupt(void *cookie)
{
    uint32_t status;
    if (padReadA750Cp(cookie, PAD_CP_RBBM_INT_0_STATUS, &status) || status == UINT32_MAX) {
        (void)armcpu_spi_mask(kPadA750GpuSpi, true);
        return;
    }
    status &= PAD_CP_A750_GPU_IRQ_MASK;
    if (!status)
        return;
    const auto &io = *static_cast<const ShengGmuIo *>(cookie);
    if (padWriteA750Cp(cookie, PAD_CP_RBBM_INT_CLEAR_CMD, status) || io.barrier(io.cookie)) {
        (void)armcpu_spi_mask(kPadA750GpuSpi, true);
        return;
    }
    native_adreno_gpu_interrupt(status);
    // Normal Metal fence waits have their own completion worker. Only enter
    // the fallback waitq when a ring-clock caller has registered for it.
    if ((status & (1u << 20)) && __atomic_load_n(&padGpuIdleWaiters, __ATOMIC_ACQUIRE)) {
        __atomic_add_fetch(&padGpuIdleWakeGeneration, 1u, __ATOMIC_RELEASE);
        thread_wakeup(event_t(&padGpuIdleEvent));
    }
}

static IOReturn padRestartA750Gpu(void *, NativeAdrenoRing *ring, uint32_t completed)
{
    if (ring != &padA750CpRing || !padA750HfiHealthy() ||
        __atomic_load_n(&padA750SmmuGlobalFault, __ATOMIC_ACQUIRE))
        return kIOReturnNotReady;
    auto &io = padA750GmuDevice.io;
    auto *context = NativeAdrenoGpuContextObject();
    uint32_t readback;
    if (!context || padWriteA750Cp(&io, PAD_CP_RBBM_INT_0_MASK, 0) ||
        padWriteA750Cp(&io, PAD_CP_CP_SQE_CNTL, 3) || io.barrier(io.cookie))
        return kIOReturnIOError;
    const auto drained = ring->busHalt(true, 100000);
    if (drained)
        return drained;
    __atomic_add_fetch(&padBlockEpoch, uint64_t(1), __ATOMIC_ACQ_REL);
    if (padWriteA750Cp(&io, PAD_CP_RBBM_SW_RESET_CMD, 1) ||
        padReadA750Cp(&io, PAD_CP_RBBM_SW_RESET_CMD, &readback))
        return kIOReturnIOError;
    IODelay(100);
    if (padWriteA750Cp(&io, PAD_CP_RBBM_SW_RESET_CMD, 0) ||
        padReadA750Cp(&io, PAD_CP_RBBM_SW_RESET_CMD, &readback))
        return kIOReturnIOError;
    if (context->writeTtbr0(context->vm()->ttbr0()))
        return kIOReturnIOError;
    __atomic_store_n(&padA750GpuContextFault, 0, __ATOMIC_RELEASE);
    PadA750CpObservation cp{};
    if (const auto started = padInitializeA750Cp(cp, true, completed))
        return started;

    // The already authenticated ZAP remains loaded outside the GX reset.
    uint32_t mode[2]{};
    if (AdrenoPM4Type7(0x66, 1, mode) != AdrenoPM4Success || ring->submitUnfenced(mode, 2) ||
        ring->idle(&padA750RingClock, 20000) ||
        padWriteA750Cp(&io, PAD_CP_RBBM_INT_CLEAR_CMD, PAD_CP_A750_GPU_IRQ_MASK) ||
        padWriteA750Cp(&io, PAD_CP_RBBM_INT_0_MASK, PAD_CP_A750_GPU_IRQ_MASK) || io.barrier(io.cookie))
        return kIOReturnIOError;
    return kIOReturnSuccess;
}

#include "PadA750Coherence.inc"

static IOReturn padPublishA750Graphics(unsigned &stage, uint32_t &irq)
{
    auto *vm = NativeAdrenoGpuContextVm();
    auto *platform = IOService::getPlatform();
    auto &io = padA750GmuDevice.io;
    if (!vm || !platform || !padA750HfiHealthy() || padA750CpRing.idle(&padA750RingClock, 20000))
        return kIOReturnNotReady;
    stage = 1;
    if (const auto status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily"))
        return status;
    OSSharedPtr<const OSSymbol> name(OSSymbol::withCString("IOAccelerator"), OSNoRetain);
    const auto *base = name ? OSMetaClass::getMetaClassWithName(name.get()) : nullptr;
    if (!base || base->getClassSize() != 136)
        return kIOReturnNotFound;
    stage = 2;
    auto *registration = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!registration)
        return kIOReturnNoResources;
    padA750AcceleratorInit();
    if (const auto status = OSMetaClass::postModLoad(registration))
        return status;
    if (native_adreno_accelerator_instance_size() != 136)
        return kIOReturnUnsupported;
    OSSharedPtr<IOService> accelerator(native_adreno_accelerator_allocate(), OSNoRetain);
    if (!accelerator || !accelerator->init() ||
        !accelerator->setProperty("MetalPluginName", "NativeAdrenoMetal") ||
        !accelerator->setProperty("MetalPluginClassName", "NativeAdrenoMetalDevice"))
        return kIOReturnNoResources;

    if (auto *timing = OSSerializer::forTarget(nullptr, padSerializeGpuTiming)) {
        accelerator->setProperty("CaihongGpuTiming", timing);
        timing->release();
    }
    if (auto *timing = OSSerializer::forTarget(nullptr, padSerializeFenceTiming)) {
        accelerator->setProperty("CaihongFenceTiming", timing);
        timing->release();
    }
    if (!padPhaseLock) padPhaseLock = IOLockAlloc();
    if (padPhaseLock) {
        if (auto *blocks = OSSerializer::forTarget(nullptr, padSerializeBlockCycles)) {
            accelerator->setProperty("CaihongGpuBlockCycles", blocks);
            blocks->release();
        }
        if (auto *phases = OSSerializer::forTarget(nullptr, padSerializeJobPhases)) {
            accelerator->setProperty("CaihongGpuJobPhases", phases);
            phases->release();
        }
    }
    if (auto *governor = OSSerializer::forTarget(nullptr, padSerializeGovernor)) {
        accelerator->setProperty("CaihongGpuGovernor", governor);
        governor->release();
    }
    if (auto *maint = OSSerializer::forTarget(nullptr, padSerializeCacheMaint)) {
        accelerator->setProperty("CaihongCacheMaint", maint);
        maint->release();
    }

    stage = 3;
    if (const auto status = padA750Submit.attach(vm, &padA750CpRing))
        return status;
    const NativeAdrenoTimeIo timerIo{&io, padReadA750Cp};
    const IOReturn timing = padA750Timer.attach(&timerIo, NativeAdrenoTimeCp);
#if defined(XNU_PAD_A750_CP_TIMESTAMPS)
    // The sheng ring stores 64 timestamp pairs starting at offset 512 in
    // its fence page. This board reserves a separate 4 KiB GPU extent.
    static_assert(padA750GpuExtents[2].bytes >= 512 + 64 * 16);
    if (!timing) {
        padA750CpRing.setTimeline(true);
        IOLog("OPD2404 A750: CP submission timestamps enabled\n");
    }
#endif
    native_adreno_wc_enabled = 0;
    if (const auto cacheStatus = padSelectGpuCoherence(vm)) return cacheStatus;
    // Turnip selects its host-cached memory type from DeviceInfo, separately
    // from the CPU mapping choice in Params. Only publish it after the live
    // GPU saw dirty CPU stores and the CPU saw the fenced GPU stores.
    if (__atomic_load_n(&padCoherenceStage, __ATOMIC_ACQUIRE) == 3 &&
        native_adreno_owned_coherent && native_adreno_io_coherent)
        padA750GraphicsInfo.flags |= NativeAdrenoDeviceCachedCoherent;
    native_gpu_dcvs[1] = 1;      // Lowest original GX point acknowledged during HFI.
    auto status = armcpu_spi_attach(kPadA750GpuSpi, false, padA750GpuInterrupt, &io, &irq, nullptr);
    if (status || (irq & 7) != 3)
        return status ? status : kIOReturnNotReady;
    if (!accelerator->attach(platform))
        return kIOReturnNotAttached;
    stage = 4;
    native_adreno_set_restart(padRestartA750Gpu, nullptr);
    // Share the actual SCM result with the upstream per-process VM selector.
    // Its in-ring path verifies a switch by reading the context bank's TTBR0
    // before clients can open, and can fall back to the idle CPU switch.
    native_adreno_cp_aperture[0] = padA750CpScmApertureSupported;
    native_adreno_cp_aperture[1] = padA750CpScmApertureSupported ?
        static_cast<uint32_t>(padA750CpScmAperture) : UINT32_MAX;
    opd2404_prepare_read_worker();
    status = native_adreno_publish(vm, &padA750Submit, &padA750CpRing, &padA750RingClock,
        timing ? nullptr : &padA750Timer, &padA750GraphicsInfo, 39, 36);
    if (status) {
        accelerator->detach(platform);
        return status;
    }
    padA750GraphicsLive = true;
    if (padWriteA750Cp(&io, PAD_CP_RBBM_INT_CLEAR_CMD, PAD_CP_A750_GPU_IRQ_MASK) ||
        padWriteA750Cp(&io, PAD_CP_RBBM_INT_0_MASK, PAD_CP_A750_GPU_IRQ_MASK) || io.barrier(io.cookie)) {
        accelerator->detach(platform);
        return kIOReturnIOError;
    }
    accelerator->registerService();
    padA750Accelerator = accelerator;
    __atomic_store_n(&padGpuIrqReady, 1u, __ATOMIC_RELEASE);
    stage = 5;
    return kIOReturnSuccess;
}

static void padStartA750Graphics()
{
    unsigned stage = 0;
    uint32_t irq = 0;
    const auto status = padPublishA750Graphics(stage, irq);
    snprintf(padA750GraphicsReport, sizeof(padA750GraphicsReport),
        "OPD2404 A750 graphics: result=%08x stage=%u irq=%08x gx_held=%u\n",
        static_cast<unsigned>(status), stage, irq, padA750GraphicsLive);
    __atomic_store_n(&padA750GraphicsReady, 1, __ATOMIC_RELEASE);
}
#endif
