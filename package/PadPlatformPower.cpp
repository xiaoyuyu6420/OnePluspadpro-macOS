// SPDX-License-Identifier: MIT
// Adapted from UniXNU-sheng's guarded platform interface, revision 00ba909.
// Publish a genuine original PMGR nub with the original unsupported AON defaults.
// No clock, idle, reset, secondary-CPU or GPU power operation is advertised.
#include "OriginalPMGRABI.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
kern_return_t OSKextLoadKextWithIdentifier(const char *);
void pad_pmgr_static_init(void) __asm__("__GLOBAL__sub_I_PadPlatformPower.cpp");
IOService *pad_original_pmgr_nub_create(IORegistryEntry *, IOService *);
uint32_t pad_original_pmgr_nub_read(IOService *);
void pad_original_pmgr_nub_write(IOService *, uint32_t);
volatile uint64_t pad_pmgr_observation[16];
}

__attribute__((noreturn)) static void unavailable(unsigned slot) {
    pad_pmgr_observation[0] = 0x100 + slot;
    panic("OPD2404 PMGR: unsupported platform operation %u", slot);
}

class PadPlatformPower : public ApplePMGR {
    OSDeclareDefaultStructors(PadPlatformPower)
public:
    void enableCPUCore(unsigned, uint64_t) override { unavailable(272); }
    void enableCPUCore(unsigned) override { unavailable(273); }
    void disableCPUCore(unsigned) override { unavailable(274); }
    void enableCPUCluster(unsigned) override { unavailable(275); }
    void disableCPUCluster(unsigned) override { unavailable(276); }
    void initCPUIdle(ml_processor_info_t *) override { unavailable(277); }
    void enterCPUIdle(UInt64 *) override { unavailable(278); }
    void exitCPUIdle(UInt64 *) override { unavailable(279); }
    void updateCPUIdle(UInt64 *) override { unavailable(280); }
#include "GuardedPMGRSlots.inc"
};
OSDefineMetaClassWithInit(PadPlatformPower, ApplePMGR, )
OSMetaClassConstructorInit(PadPlatformPower, ApplePMGR, )
OSDefineBasicStructors(PadPlatformPower, ApplePMGR)
void *PadPlatformPower::operator new(size_t bytes) { return OSObject::operator new(bytes); }
void PadPlatformPower::operator delete(void *p, size_t bytes) { OSObject::operator delete(p, bytes); }
static_assert(sizeof(PadPlatformPower) == 0x738d8, "Original macOS provider storage");

static const OSMetaClass *lookup(const char *text) {
    const OSSymbol *name = OSSymbol::withCString(text);
    const OSMetaClass *meta = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    OSSafeReleaseNULL(name);
    return meta;
}

extern "C" void sheng_pmgr_run(void);
extern "C" void sheng_pmgr_run(void) {
    unsigned mode = 0;
    if (!PE_parse_boot_argn("pmgr", &mode, sizeof(mode)) || mode != 2) return;
    if (pad_pmgr_observation[0]) return;
    pad_pmgr_observation[0] = 1;
    if (OSKextLoadKextWithIdentifier("com.apple.driver.ApplePMGR"))
        panic("OPD2404 PMGR: original component failed to load");
    const OSMetaClass *parent = lookup("ApplePMGR"), *nubMeta = lookup("ApplePMGRNub");
    if (!parent || parent != &ApplePMGR::gMetaClass || parent->getClassSize() != 0x738d8 ||
        !nubMeta || nubMeta->getClassSize() != 0x740)
        panic("OPD2404 PMGR: original class layout differs");
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) panic("OPD2404 PMGR: cannot begin class registration");
    pad_pmgr_static_init();
    if (OSMetaClass::postModLoad(handle)) panic("OPD2404 PMGR: class registration failed");
    auto *provider = new PadPlatformPower;
    auto *description = new IORegistryEntry;
    if (!provider || !description || !provider->init() || !description->init())
        panic("OPD2404 PMGR: object initialization failed");
    description->setName("opd2404-platform-power");
    IOService *nub = pad_original_pmgr_nub_create(description, provider);
    uintptr_t bound = 0;
    if (nub) memcpy(&bound, reinterpret_cast<const char *>(nub) + 0x88, sizeof(bound));
    if (!nub || nub->getMetaClass() != nubMeta || !provider->metaCast("ApplePMGR") ||
        bound != reinterpret_cast<uintptr_t>(provider))
        panic("OPD2404 PMGR: original nub/provider binding failed");
    // Keep the original base provider's exact no-hardware AON behavior.
    const uint32_t before = pad_original_pmgr_nub_read(nub);
    pad_original_pmgr_nub_write(nub, before | 4U);
    const uint32_t after = pad_original_pmgr_nub_read(nub);
    if (before != UINT32_MAX || after != UINT32_MAX)
        panic("OPD2404 PMGR: original unsupported AON behavior differs");
    IOService *platform = IOService::getPlatform();
    if (!platform || !provider->attach(platform) || !provider->start(platform) ||
        !nub->attach(provider) || !nub->start(provider))
        panic("OPD2404 PMGR: service lifecycle failed");
    provider->registerService(kIOServiceSynchronous);
    nub->registerService(kIOServiceSynchronous);
    auto matching = IOService::serviceMatching("ApplePMGRNub");
    IOService *matched = matching ? IOService::waitForMatchingService(matching, 1000000) : nullptr;
    OSSafeReleaseNULL(matching);
    if (matched != nub || matched->getMetaClass() != nubMeta || nub->getProvider() != provider ||
        provider->getProvider() != platform)
        panic("OPD2404 PMGR: original nub publication failed");
    pad_pmgr_observation[1] = before;
    pad_pmgr_observation[2] = after;
    pad_pmgr_observation[3] = reinterpret_cast<uintptr_t>(provider);
    pad_pmgr_observation[4] = reinterpret_cast<uintptr_t>(nub);
    pad_pmgr_observation[0] = 2;
    OSSafeReleaseNULL(matched);
    OSSafeReleaseNULL(description);
    printf("OPD2404 PMGR: original nub published; unsupported power operations remain guarded\n");
}
