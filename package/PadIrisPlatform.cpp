// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <sys/errno.h>
#include "PadIrisPlatform.h"
#include "PadQualcommScm.h"
#include "QcomScm.h"
#include "QcomRpmh.h"
#include "PadIrisClock.h"
#include "PadPlatformLock.h"

extern "C" boolean_t pmap_valid_page(ppnum_t);
namespace {
struct Window {
    IOMemoryMap *map = nullptr;
    uintptr_t base = 0;
    bool open(uint64_t physical, uint32_t length, IOOptionBits attr = kIOMapInhibitCache) {
        auto *memory = IODeviceMemory::withRange(physical, length);
        if (!memory) return false;
        map = memory->map(kIOMapAnywhere | attr);
        memory->release();
        base = map ? map->getVirtualAddress() : 0;
        return base != 0;
    }
    ~Window() { if (map) map->release(); }
};
uint32_t rd(uintptr_t base, unsigned off)
{
    return *reinterpret_cast<volatile uint32_t *>(base + off);
}
void wr(uintptr_t base, unsigned off, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t *>(base + off) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}
struct Power {
    Window gcc, cc, vpu;
    pad_iris_clock_state clock{};
    pad_iris_clock_io io;
};
static uint32_t clockRead(void *ptr, pad_iris_clock_window w, uint32_t off)
{
    auto &p = *static_cast<Power *>(ptr);
    return rd(w == PadIrisVideoGcc ? p.gcc.base : p.cc.base, off);
}
static void clockWrite(void *ptr, pad_iris_clock_window w, uint32_t off, uint32_t value)
{
    auto &p = *static_cast<Power *>(ptr);
    wr(w == PadIrisVideoGcc ? p.gcc.base : p.cc.base, off, value);
}
static void delay(void *, unsigned us) { IODelay(us); }

// DRV2 channel 0 has three active TCSs. Slot 2 is separate from the tablet's
// PCIe and Adreno startup requests. Serialize the IRQ enable update with PCIe.
int vote(PadIrisBootStatus &s)
{
    Window db, rsc;
    constexpr unsigned bytes = 0x20000, slot = 2, bit = 1u << slot;
    if (!db.open(0x81c60000, bytes) || !rsc.open(0x17a20000, 0x10000)) return ENOMEM;
    if (rd(rsc.base, 0) != 0x30200 || rd(rsc.base, 0xc) != 0x800c8104) return ENODEV;
    auto *copy = static_cast<uint8_t *>(IOMallocData(bytes));
    if (!copy) return ENOMEM;
    for (unsigned i = 0; i < bytes; i += 4) {
        const uint32_t word = rd(db.base, i);
        memcpy(copy + i, &word, 4);
    }
    QcomRpmhResource rail[3]{};
    uint32_t values[3]{};
    const char *names[] = {"mxc.lvl", "mmcx.lvl", "MM1"};
    bool found = true;
    for (unsigned i = 0; i < 3; ++i) {
        if (qcom_cmd_db_find(copy, bytes, names[i], &rail[i])) {found = false; break;}
        s.resourceMask |= 1u << i;
        if (i < 2 && (((rail[i].address >> 16) & 7) != 3 ||
                      qcom_rpmh_level_index(&rail[i], 256, &values[i]))) {found = false; break;}
    }
    IOFreeData(copy, bytes);
    if (!found || ((rail[2].address >> 16) & 7) != 5) return ENODEV;
    values[2] = (1u << 30) | (1u << 29) | 1u;
    const auto l = qcom_rsc_layout(rd(rsc.base, 0));
    const uintptr_t tcs = rsc.base + 0xd00, own = tcs + slot*l.tcs_stride;
    PadPlatformGuard guard(PadPlatformResource::Rpmh);
    if (!guard) return ENOMEM;
    s.irqEnable = rd(tcs, 0);
    s.tcsState = rd(own, l.status);
    s.tcsControl = rd(own, l.control);
    if (s.irqEnable == UINT32_MAX || (rd(tcs, l.irq_status) & bit) || s.tcsState != 1 ||
        s.tcsControl || rd(own, l.cmd_enable) || rd(own, l.wait_for_cmpl))
        return EBUSY;
    const uint32_t addresses[] = {rail[0].address, rail[1].address, rail[2].address};
    QcomRpmhWrite ops[24];
    unsigned n = qcom_rpmh_active_request(&l, slot, addresses, values, 3, ops, 24);
    if (!n) return EINVAL;
    wr(tcs, 0, s.irqEnable | bit);
    for (unsigned i = 0; i < n; ++i) wr(tcs, ops[i].offset, ops[i].value);
    for (unsigned i = 0; !(rd(tcs, l.irq_status) & bit) || rd(own, l.status) != 1; ++i) {
        if (i == 2000) return ETIMEDOUT;
        IODelay(10);
    }
    bool complete = true;
    for (unsigned i = 0; i < 3; ++i) {
        constexpr uint32_t done = (1u << 16) | (1u << 8);
        if ((rd(own, 0x40 + i*l.cmd_stride) & done) != done) complete = false;
    }
    wr(own, l.control, 1u << 16);
    n = qcom_rpmh_finish(&l, slot, ops, 24);
    for (unsigned i = 0; i < n; ++i) wr(tcs, ops[i].offset, ops[i].value);
    wr(own, l.wait_for_cmpl, 0);
    wr(tcs, 0, (rd(tcs, 0) & ~bit) | (s.irqEnable & bit));
    return complete ? 0 : EIO;
}
bool pas(PadIrisBootStatus &s, unsigned cmd, unsigned args, uint64_t x = 0, uint64_t y = 0)
{
    s.firmwareCommand = cmd;
    const auto call = padScmCall(qcom_scm_fn(QCOM_SCM_SVC_PIL, cmd), args, 9, x, y);
    s.scmTransport = call.transport; s.scmResult = call.result;
    return !call.transport && !call.result;
}
int load(const PadIrisFirmware &fw, PadIrisBootStatus &s, bool &initialized)
{
    for (uint64_t at = PAD_IRIS_REGION_BASE; at < (uint64_t)PAD_IRIS_REGION_BASE + PAD_IRIS_REGION_BYTES; at += PAGE_SIZE)
        if (pmap_valid_page((ppnum_t)(at >> PAGE_SHIFT))) return EBUSY;
    Window region;
    if (!region.open(PAD_IRIS_REGION_BASE, PAD_IRIS_REGION_BYTES, kIOMapWriteCombineCache)) return ENOMEM;
    auto *meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous, fw.metadata_bytes, UINT64_C(0xfffffffff000));
    if (!meta) return ENOMEM;
    if (meta->prepare() != kIOReturnSuccess) { meta->release(); return ENOMEM; }
    IOByteCount contiguous = 0;
    uint64_t phys = meta->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
    int error = EINVAL;
    if (phys && !(phys & 4095) && contiguous >= fw.metadata_bytes) {
        void *va = meta->getBytesNoCopy();
        memcpy(va, fw.metadata, fw.metadata_bytes);
        uint64_t ctr;
        __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
        const size_t line = 4u << ((ctr >> 16) & 15);
        for (size_t off = 0; off < fw.metadata_bytes; off += line)
            __asm__ volatile("dc cvac, %0" :: "r"(reinterpret_cast<uintptr_t>(va) + off) : "memory");
        __asm__ volatile("dsb sy" ::: "memory");
        initialized = pas(s, QCOM_SCM_PAS_INIT_IMAGE, qcom_scm_args(2, 0, QCOM_SCM_RW, 0), phys);
        error = initialized ? 0 : EIO;
    }
    // Secure firmware consumes the metadata synchronously in PAS_INIT_IMAGE.
    meta->complete(); meta->release();
    if (error) return error;
    s.step = 6;
    if (!pas(s, QCOM_SCM_PAS_MEM_SETUP, 3, PAD_IRIS_REGION_BASE, qcom_mdt_span(&fw.image))) return EIO;
    for (unsigned i = 0; i < fw.image.count; ++i) {
        const auto &seg = fw.image.segment[i];
        if (!seg.load) continue;
        auto *dest = reinterpret_cast<uint8_t *>(region.base + fw.offsets[i]);
        if (seg.file_size) memcpy(dest, fw.file + seg.file_offset, seg.file_size);
        bzero(dest + seg.file_size, seg.memory_size - seg.file_size);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    s.step = 7;
    if (!pas(s, QCOM_SCM_PAS_AUTH_AND_RESET, 1)) return EIO;
    s.step = 8;
    const auto protect = padScmCall(qcom_scm_fn(0x0c, 8), 4, 0, PAD_IRIS_COMMAND_IOVA,
                                    PAD_IRIS_CP_BASE, PAD_IRIS_CP_BYTES);
    s.scmTransport = protect.transport; s.scmResult = protect.result;
    return !protect.transport && !protect.result ? 0 : EIO;
}
int receive(uintptr_t v, PadIrisHfi &h, const PadIrisReply &reply, PadIrisBootStatus &s)
{
    // Poll only the bounded startup exchange. The firmware writes the Gen2
    // response to the message ring. A doorbell by itself never confirms init.
    for (unsigned i = 0; i < 500; ++i) {
        const uint32_t irq = rd(v, 0xb000c);
        if (irq & 8) return EIO;
        if (irq & 4) wr(v, 0xa001c, 1);
        int status = pad_iris_hfi_response(&h, &reply, &s.response);
        if (status < 0) return EIO;
        if (status > 0) return 0;
        IOSleep(2);
    }
    return ETIMEDOUT;
}
int start(Power &power, PadIrisHfi &h, PadIrisBootStatus &s)
{
    uintptr_t v = power.vpu.base;
    wr(v, 0xa0064, h.deviceAddress);
    wr(v, 0xa0068, PadIrisSharedBytes);
    wr(v, 0xa0054, h.deviceAddress);
    wr(v, 0xa0050, 1);
    wr(v, 0xa0060, h.deviceAddress + PadIrisMapOffset);
    wr(v, 0xa0024, PadIrisTimer);
    wr(v, 0xa0028, 3 * 4096);
    wr(v, 0xa005c, h.deviceAddress + PadIrisSfrOffset + 1);
    wr(v, 0xa0048, 1);
    for (unsigned i = 0;; ++i) {
        s.controllerStatus = rd(v, 0xa004c);
        if (s.controllerStatus & 14u) return EIO;
        if (s.controllerStatus & 1u) break;
        if (i >= 999) return ETIMEDOUT;
        IODelay(75);
    }
    wr(v, 0xa0148, 1);
    wr(v, 0xa0168, 0);
    s.step = 10;
    PadIrisReply init{};
    if (pad_iris_hfi_init_command(&h, &init)) return EIO;
    wr(v, 0xa0150, 1);
    int error = receive(v, h, init, s);
    if (error) return error;
    s.systemAck = 1;
    for (uint32_t codec = 1; codec <= 4; ++codec) {
        const uint32_t sid = codec;
        const unsigned bit = 1u << (codec - 1);
        PadIrisReply response{};
        if (pad_iris_hfi_session(&h, PadIrisOpen, sid, codec, 320, 192, &response)) return EIO;
        wr(v, 0xa0150, 1);
        if ((error = receive(v, h, response, s))) return error;
        s.opens |= bit;
        if (pad_iris_hfi_session(&h, PadIrisConfigure, sid, codec, 320, 192, &response)) return EIO;
        wr(v, 0xa0150, 1);
        if (pad_iris_hfi_session(&h, PadIrisClose, sid, codec, 320, 192, &response)) return EIO;
        wr(v, 0xa0150, 1);
        if ((error = receive(v, h, response, s))) return error;
        s.closes |= bit;
    }
    return 0;
}
}

int padIrisBootFirmware(const PadIrisFirmware &fw, PadIrisHfi &h, PadIrisBootStatus &s)
{
    Power p{};
    s.step = 1;
    int error = vote(s);
    if (error) return error;
    s.step = 2;
    if (!p.gcc.open(PAD_IRIS_GCC_BASE, 0x33000) || !p.cc.open(PAD_IRIS_CC_BASE, PAD_IRIS_CC_SIZE) ||
        !p.vpu.open(PAD_IRIS_VPU_BASE, PAD_IRIS_VPU_BYTES)) return ENOMEM;
    p.io = {&p, clockRead, clockWrite, delay};
    s.step = 3;
    if (!pad_iris_clock_configure(&p.io, &p.clock, 588000000) ||
        !pad_iris_clock_controller_on(&p.io, &p.clock) || !pad_iris_clock_hardware_on(&p.io, &p.clock)) {
        s.clockStep = p.clock.failed_step; s.clockValue = p.clock.failed_value;
        error = EIO;
    } else {
        s.step = 4;
        constexpr struct {uint32_t offset, value, mask;} presets[] = {
            {0xb0088,0,0x11}, {0x13030,0x33332222,~0u}, {0x13034,0x44444444,~0u}, {0x13038,0x1022,~0u},
            {0x13040,0,~0u}, {0x13048,0xffff,~0u}, {0x13430,0x33332222,~0u}, {0x13434,0x44444444,~0u},
            {0x13438,0x1022,~0u}, {0x13440,0,~0u}, {0x13448,0xffff,~0u}, {0xa013c,0x99,~0u}
        };
        for (const auto &preset : presets) {
            uint32_t old = preset.mask == ~0u ? 0 : rd(p.vpu.base, preset.offset);
            wr(p.vpu.base, preset.offset, (old & ~preset.mask) | preset.value);
        }
        wr(p.vpu.base, 0x1a018, 1);
        wr(p.vpu.base, 0x1a008, 3);
        wr(p.vpu.base, 0x17040, 1);
        s.step = 5;
        bool initialized = false;
        error = load(fw, s, initialized);
        if (!error) {
            s.step = 9;
            error = start(p, h, s);
        }
        if (initialized) {
            const auto shutdown = padScmCall(qcom_scm_fn(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_SHUTDOWN), 1, 9);
            if (shutdown.transport || shutdown.result) {
                s.shutdownError = EIO;
                return error ? error : EIO;
            }
        }
    }
    if (p.clock.hardware_on) pad_iris_clock_hardware_off(&p.io, &p.clock);
    if (p.clock.controller_on) pad_iris_clock_controller_off(&p.io, &p.clock);
    return error;
}
