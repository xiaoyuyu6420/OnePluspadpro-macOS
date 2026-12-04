// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOLib.h>

enum class PadPlatformResource { AppsSmmu, Rpmh };
extern "C" IOLock *padPlatformLock(PadPlatformResource resource);
class PadPlatformGuard {
    IOLock *mutex;
public:
    explicit PadPlatformGuard(PadPlatformResource resource) : mutex(padPlatformLock(resource)) { if (mutex) IOLockLock(mutex); }
    ~PadPlatformGuard() { if (mutex) IOLockUnlock(mutex); }
    explicit operator bool() const { return mutex != nullptr; }
    PadPlatformGuard(const PadPlatformGuard &) = delete;
    PadPlatformGuard &operator=(const PadPlatformGuard &) = delete;
};
