// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
struct PadIrisHfi;
PadIrisHfi *padIrisCommandQueues();
struct PadIrisDmaStatus {
    unsigned step, commandBank, commandSlot, asid, tablePages, dmaPages;
    unsigned id0, id1, id2, control;
    int detail;
};
int padIrisPrepareCommandDomain(uintptr_t, PadIrisDmaStatus &);
int padIrisPreparePixelDomain(uintptr_t, uint32_t bytes, PadIrisDmaStatus &);
