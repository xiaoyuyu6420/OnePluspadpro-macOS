// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// GCC + 0x52010 is shared by the WCN7850 and pogo UARTs. Returns the vote
// word observed before updating mask, or UINT32_MAX if the register was unavailable.
uint32_t padUpdateQupSerialVotes(volatile uint32_t *reg, uint32_t mask, uint32_t value);
