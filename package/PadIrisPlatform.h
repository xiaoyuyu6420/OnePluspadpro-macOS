// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "PadIrisBoard.h"
#include "PadIrisHfi.h"
struct PadIrisBootStatus {
    unsigned step, clockStep, clockValue, firmwareCommand, controllerStatus, systemAck, response;
    unsigned opens, closes, irqEnable, tcsState, tcsControl, resourceMask;
    int64_t scmTransport;
    uint64_t scmResult;
    int error, shutdownError;
};
int padIrisBootFirmware(const PadIrisFirmware &, PadIrisHfi &, PadIrisBootStatus &);
