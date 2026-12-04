// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLocks.h>
#include "PadQupSerialVote.h"

uint32_t padUpdateQupSerialVotes(volatile uint32_t *reg, uint32_t mask, uint32_t value)
{
    // Both clients run on kernel threads and can start independently.
    static IOLock *shared;
    auto *lock = __atomic_load_n(&shared, __ATOMIC_ACQUIRE);
    if (!lock) {
        auto *fresh = IOLockAlloc();
        if (!fresh) return UINT32_MAX;
        if (__atomic_compare_exchange_n(&shared, &lock, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            lock = fresh;
        else
            IOLockFree(fresh);
    }
    IOLockLock(lock);
    const uint32_t previous = *reg;
    const uint32_t updated = (previous & ~mask) | (value & mask);
    if (previous != UINT32_MAX && updated != previous) {
        *reg = updated;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    IOLockUnlock(lock);
    return previous;
}
