// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 IOKit audio service (ShengAudio ABI compatible) for macOS CoreAudio HAL plug-in.
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include "ShengAudioAbi.h"

extern "C" IOBufferMemoryDescriptor *opd2404_audio_memory(uint32_t type);
extern "C" int opd2404_audio_request(uint32_t selector);
extern "C" vm_offset_t phystokv(uint64_t pa);
extern "C" uint64_t pmap_find_pa(void *pmap, uint64_t va);

extern "C" {
volatile int32_t opd2404_audio_service_stats[8];
volatile uint64_t opd2404_audio_clock_stats[4];
}

// Updates CoreAudio's cached 24 MHz host clock constant in the shared cache backing page
// to match SM8650's 19.2 MHz ARM generic timer frequency (prevents 26.7 ms vs 21.3 ms drift).
static IOReturn setHostClock(task_t task, uint64_t address)
{
    constexpr uint64_t kApple24Mhz = 0x4176e36000000000ULL; // 24000000.0
    opd2404_audio_clock_stats[1] = address;
    opd2404_audio_clock_stats[2] = 0;
    opd2404_audio_clock_stats[3] = 0;
    opd2404_audio_clock_stats[0] = 1;
    if ((address & 7) || address < 0x180000000ULL || address >= 0x400000000ULL)
        return kIOReturnBadArgument;
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withAddressRange(address, 8, kIODirectionOut, task);
    if (!memory) return kIOReturnNoMemory;
    opd2404_audio_clock_stats[0] = 2;
    IOReturn r = memory->prepare();
    if (r != kIOReturnSuccess) {
        memory->release();
        return r;
    }
    uint64_t seen = 0;
    opd2404_audio_clock_stats[0] = 3;
    r = copyin(address, &seen, 8) ? kIOReturnNotReadable : kIOReturnNoResources;
    opd2404_audio_clock_stats[3] = seen;
    const uint64_t pa = (r == kIOReturnNoResources) ? pmap_find_pa(get_task_pmap(task), address) : 0;
    opd2404_audio_clock_stats[2] = pa;
    if (pa) {
        opd2404_audio_clock_stats[0] = 4;
        volatile uint64_t *value = reinterpret_cast<volatile uint64_t *>(phystokv(pa));
        mach_timebase_info_data_t tb{};
        clock_timebase_info(&tb);
        const uint64_t hz = 1000000000ULL * tb.denom / tb.numer;
        const unsigned top = 63 - static_cast<unsigned>(__builtin_clzll(hz));
        const uint64_t bits = (static_cast<uint64_t>(1023 + top) << 52) |
                              ((hz << (52 - top)) & ((1ULL << 52) - 1));
        r = kIOReturnUnsupported;
        if (*value == seen && (seen == kApple24Mhz || seen == bits)) {
            opd2404_audio_clock_stats[0] = 5;
            *value = bits;
            __asm__ volatile("dsb sy" ::: "memory");
            opd2404_audio_clock_stats[0] = 0;
            r = kIOReturnSuccess;
        }
    }
    memory->complete();
    memory->release();
    return r;
}

class ShengAudio : public IOService {
    OSDeclareDefaultStructors(ShengAudio)
public:
    bool startAudio() {
        setProperty("NativeSandboxGrantProcess",
                    "coreaudiod,com.apple.audio.DriverHelper,com.apple.audio.Core-Audio-Driver-Service.helper");
        setProperty("IOUserClientClass", "ShengAudioUserClient");
        registerService();
        return true;
    }
};
OSDefineMetaClassAndStructors(ShengAudio, IOService)

class ShengAudioUserClient : public IOUserClient {
    OSDeclareDefaultStructors(ShengAudioUserClient)
    task_t owner = nullptr;
public:
    bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) override {
        if (!IOUserClient::initWithTask(task, security, type, properties)) return false;
        owner = task;
        return true;
    }
    bool start(IOService *provider) override {
        if (!OSDynamicCast(ShengAudio, provider) || !IOUserClient::start(provider)) return false;
        opd2404_audio_service_stats[1] = opd2404_audio_service_stats[1] + 1;
        return true;
    }
    IOReturn clientClose() override {
        opd2404_audio_request(ShengAudioStopOutput);
        opd2404_audio_request(ShengAudioStopInput);
        opd2404_audio_service_stats[2] = opd2404_audio_service_stats[2] + 1;
        terminate();
        return kIOReturnSuccess;
    }
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override {
        IOBufferMemoryDescriptor *m = opd2404_audio_memory(type);
        if (!m) return kIOReturnBadArgument;
        *options = 0;
        *memory = m;
        opd2404_audio_service_stats[5] = opd2404_audio_service_stats[5] + 1;
        return kIOReturnSuccess;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        if (selector == ShengAudioSetHostClock && args->scalarInputCount == 1 && !args->structureInputSize)
            return setHostClock(owner, args->scalarInput[0]);
        if (selector > ShengAudioStopInput || args->scalarInputCount || args->structureInputSize)
            return kIOReturnBadArgument;
        opd2404_audio_service_stats[3] = opd2404_audio_service_stats[3] + 1;
        if (opd2404_audio_request(selector)) {
            opd2404_audio_service_stats[4] = opd2404_audio_service_stats[4] + 1;
            return kIOReturnNotReady;
        }
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(ShengAudioUserClient, IOUserClient)

extern "C" void opd2404_audio_service_start(void)
{
    ShengAudio *audio = OSTypeAlloc(ShengAudio);
    if (!audio || !audio->init() || !audio->attach(IOService::getPlatform())) {
        if (audio) audio->release();
        opd2404_audio_service_stats[0] = -1;
        return;
    }
    if (!audio->start(IOService::getPlatform()) || !audio->startAudio()) {
        opd2404_audio_service_stats[0] = -2;
        audio->detach(IOService::getPlatform());
        audio->release();
        return;
    }
    opd2404_audio_service_stats[0] = 1;
    audio->release();
}
