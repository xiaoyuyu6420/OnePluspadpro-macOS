// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef PAD_HANDOFF_WATCHDOG_H
#define PAD_HANDOFF_WATCHDOG_H

#define PAD_HANDOFF_WATCHDOG_GUID { 0x44f99d89, 0x3900, 0x46f1, { 0x94, 0x4c, 0x5d, 0xd6, 0xe7, 0xec, 0x0f, 0x13 } }

typedef struct {
  EFI_STATUS (EFIAPI *Prepare)(VOID);
} PAD_HANDOFF_WATCHDOG_PROTOCOL;

#endif
