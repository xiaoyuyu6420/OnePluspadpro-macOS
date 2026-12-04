// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// Board transport between the WCN7850 HOGP client and its IOHIDDevice.
enum {
    kPadCoverDetach = 2, kPadCoverBattery = 6, kPadCoverAttachMap = 7, kPadCoverInput = 8,
    kPadCoverAttachNative = 9, kPadCoverTrackpad = 10,
    kPadCoverSerialBytes = 17, kPadCoverMaxMap = 512, kPadCoverMaxInput = 512,
    kPadCoverCommandBytes = 1 + kPadCoverSerialBytes + kPadCoverMaxMap
};
