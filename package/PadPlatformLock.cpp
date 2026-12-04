// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "PadPlatformLock.h"

extern "C" IOLock *padPlatformLock(PadPlatformResource resource)
{
    static IOLock *locks[2];
    IOLock *&lock = locks[static_cast<unsigned>(resource)];
    IOLock *expected = __atomic_load_n(&lock, __ATOMIC_ACQUIRE);
    if (expected) return expected;
    auto *fresh = IOLockAlloc();
    if (!fresh) return nullptr;
    if (__atomic_compare_exchange_n(&lock, &expected, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return fresh;
    IOLockFree(fresh);
    return expected;
}
