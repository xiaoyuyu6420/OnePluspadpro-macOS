// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <sys/errno.h>
#include "PadIrisBoard.h"
#include "PadIrisDma.h"
#include "PadIrisBuffers.h"
#include "PadIrisPlatform.h"
#include "PadQualcommScm.h"
#include "QcomScm.h"

extern "C" volatile int native_gpu_addon_stage;
namespace {
struct IrisState {
    int error;
    int64_t pasCall;
    uint64_t pasSupported, span, metadata;
    unsigned headers, loads, commandMatches, pixelMatches;
    PadIrisDmaStatus dma;
    PadIrisDmaStatus pixel;
    int dmaError;
    int pixelError;
    PadIrisBootStatus boot;
};
IrisState state;
unsigned phase;
void firmwareWorker(void *smmu, wait_result_t)
{
    thread_set_thread_name(current_thread(), "caihong-iris33");
    auto pas = padScmCall(qcom_scm_fn(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_IS_SUPPORTED), qcom_scm_args(1, 0, 0, 0), 9);
    state.pasCall = pas.transport;
    state.pasSupported = pas.result;
    unsigned attempts = 0;
    while (native_gpu_addon_stage < 1 && ++attempts < 240) IOSleep(500);
    if (native_gpu_addon_stage < 1) state.error = ETIMEDOUT;
    else {
        PadIrisFirmware *fw = IONewZero(PadIrisFirmware, 1);
        if (!fw) state.error = ENOMEM;
        else {
            state.error = opd2404_iris_read_firmware(fw);
            if (!state.error) {
                state.headers = fw->image.count;
                state.span = qcom_mdt_span(&fw->image);
                state.metadata = fw->metadata_bytes;
                state.loads = fw->loads;
            }
            if (!state.error && !state.pasCall && state.pasSupported == 1) {
                state.dmaError = padIrisPrepareCommandDomain(reinterpret_cast<uintptr_t>(smmu), state.dma);
                uint64_t pixelBytes = 0;
                for (unsigned codec = 1; !state.dmaError && codec <= 4; ++codec) {
                    PadIrisBufferLayout b{};
                    if (pad_iris_layout(codec, 320, 192, 4, 2, &b)) {state.pixelError = EINVAL; break;}
                    const uint64_t refBytes = ((uint64_t)b.dpb + 4095) & ~UINT64_C(4095);
                    const uint64_t bytes = 4ull * b.raw + b.references * refBytes;
                    if (pixelBytes < bytes) pixelBytes = bytes;
                }
                if (!state.dmaError && !state.pixelError && pixelBytes <= UINT32_MAX)
                    state.pixelError = padIrisPreparePixelDomain(reinterpret_cast<uintptr_t>(smmu), (uint32_t)pixelBytes, state.pixel);
                auto *queues = padIrisCommandQueues();
                if (!state.dmaError && !state.pixelError && queues) state.boot.error = padIrisBootFirmware(*fw, *queues, state.boot);
            }
            opd2404_iris_release_firmware(fw);
            IODelete(fw, PadIrisFirmware, 1);
        }
    }
    __atomic_store_n(&phase, 2u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}
}

extern "C" void opd2404_iris33_start(uintptr_t smmu)
{
    unsigned idle = 0;
    if (!smmu || !__atomic_compare_exchange_n(&phase, &idle, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    auto reg = [smmu](unsigned off) {
        return *reinterpret_cast<volatile uint32_t *>(smmu + off);
    };
    // Reuse the apps SMMU mapping held by the storage driver. Check for
    // matching entries (including masks) before either NS stream is claimed.
    const uint32_t id0 = reg(0x20);
    if (id0 != UINT32_MAX && (id0 & (1u << 27)) && !(reg(0) & (1u << 3))) {
        for (unsigned i = 0; i < (id0 & 255) && i < 128; ++i) {
            const uint32_t entry = reg(0x800 + i * 4);
            if (!(entry >> 31)) continue;
            const unsigned bits = ~(entry >> 16) & 0x7fff;
            if (!((entry ^ PAD_IRIS_COMMAND_SID) & bits)) ++state.commandMatches;
            if (!((entry ^ PAD_IRIS_PIXEL_SID) & bits)) ++state.pixelMatches;
        }
    } else {
        state.commandMatches = state.pixelMatches = UINT32_MAX;
    }
    thread_t worker = THREAD_NULL;
    if (kernel_thread_start(firmwareWorker, reinterpret_cast<void *>(smmu), &worker) == KERN_SUCCESS)
        thread_deallocate(worker);
    else {
        state.error = EAGAIN;
        __atomic_store_n(&phase, 2u, __ATOMIC_RELEASE);
    }
}

extern "C" unsigned opd2404_iris33_report(char *dst, size_t size)
{
    if (__atomic_load_n(&phase, __ATOMIC_ACQUIRE) != 2) return 0;
    const auto &d = state.dma;
    int n = snprintf(dst, size, "OPD2404 iris33: firmware_errno=%d phdrs=%u loads=%u span=%llu meta=%llu pas_rc=%lld pas_supported=%llu cmd_matches=%u pixel_matches=%u dma_step=%u dma_errno=%d detail=%d cb=%u slot=%u asid=%u tables=%u pages=%u id0=%u id1=%u id2=%u scr0=%u\n",
                     state.error, state.headers, state.loads, state.span, state.metadata, state.pasCall,
                     state.pasSupported, state.commandMatches, state.pixelMatches, d.step, state.dmaError, d.detail,
                     d.commandBank, d.commandSlot, d.asid, d.tablePages, d.dmaPages, d.id0, d.id1, d.id2, d.control);
    if (n <= 0 || static_cast<size_t>(n) >= size) return 0;
    const auto &b = state.boot;
    int more = snprintf(dst+n, size-n, "OPD2404 iris33-boot: step=%u error=%d clock=%u clock_value=%u command=%u transport=%lld result=%llu ctrl=%u ack=%u response=%u shutdown=%d opens=%u closes=%u rpmh_resources=%u irq_enable=%u tcs_status=%u tcs_control=%u pixel_step=%u pixel_cb=%u pixel_slot=%u pixel_pages=%u pixel_error=%d\n",
        b.step, b.error, b.clockStep, b.clockValue, b.firmwareCommand, b.scmTransport, b.scmResult, b.controllerStatus,
        b.systemAck, b.response, b.shutdownError, b.opens, b.closes, b.resourceMask, b.irqEnable, b.tcsState, b.tcsControl,
        state.pixel.step, state.pixel.commandBank, state.pixel.commandSlot, state.pixel.dmaPages, state.pixelError);
    return more > 0 && (size_t)more < size-n ? (unsigned)(n+more) : (unsigned)n;
}
