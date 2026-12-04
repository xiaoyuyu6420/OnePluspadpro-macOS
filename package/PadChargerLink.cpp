// SPDX-License-Identifier: BSD-2-Clause-Patent
// Observe the AP/ADSP transport used by the OPD2404 PM8550 charger.
// Snapshot the current descriptors without consuming the remote's messages.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSSharedPtr.h>
#include "QcomSmem.h"
#include "QcomSmp2p.h"

extern "C" unsigned opd2404_charger_report(char *out, size_t room)
{
    // /reserved-memory/smem_region@81d00000, /soc/qcom,smp2p-adsp.
    constexpr uint32_t length = 0x200000;
    OSSharedPtr<IOMemoryDescriptor> memory(IOMemoryDescriptor::withPhysicalAddress(
        0x81d00000, length, kIODirectionIn), OSNoRetain);
    OSSharedPtr<IOMemoryMap> map(memory ? memory->map(kIOMapInhibitCache | kIOMapReadOnly) : nullptr,
                                 OSNoRetain);
    int partition = QcomSmemNoTable, slave = -1;
    uint32_t present = 0, fifo[4] = {};
    if (map) {
        QcomSmem smem{reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()), length};
        QcomSmemPartition part{};
        partition = qcom_smem_partition(&smem, QCOM_SMEM_HOST_APPS, 2, &part);
        constexpr uint16_t items[] = {443, 429, 478, 479, 480};
        if (partition == QcomSmemOk) {
            for (unsigned i = 0; i < sizeof(items) / sizeof(items[0]); ++i) {
                uint32_t at, bytes;
                if (qcom_smem_find(&smem, &part, items[i], &at, &bytes) ||
                    (at & 3) || at > length || bytes > length - at) continue;
                present |= 1u << i;
                if (items[i] == 443 && bytes >= QCOM_SMP2P_ITEM_BYTES) {
                    QcomSmp2p state{};
                    state.in = reinterpret_cast<volatile uint32_t *>(smem.base + at);
                    if (qcom_smp2p_check_in(state.in, 0, 2) == 0) {
                        int entry = qcom_smp2p_find_in(&state, "slave-kernel");
                        if (entry >= 0) slave = static_cast<int>(qcom_smp2p_in_value(&state, entry));
                    }
                } else if (items[i] == 478 && bytes >= 32) {
                    for (unsigned word = 0; word < 4; ++word)
                        fifo[word] = qcom_smem_read32(&smem, at + word * 4);
                }
            }
        }
    }
    int n = snprintf(out, room, "OPD2404 charger-link: map=%u partition=%d items=%x slave=%d fifo=%u,%u,%u,%u\n",
                     map ? 1u : 0u, partition, present, slave, fifo[0], fifo[1], fifo[2], fifo[3]);
    return n > 0 && static_cast<size_t>(n) < room ? static_cast<unsigned>(n) : 0;
}
