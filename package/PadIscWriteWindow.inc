// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "PadIscGeometry.h"

static uint64_t gIscWriteFirst, gIscWriteBlocks;
static uint32_t gIscLogicalBlock = 4096;
static bool gIscPublished;

static bool padIscReserved(uint64_t first, uint64_t blocks)
{
    // The shared store and trace integrations must never open this tail.
    return first <= kIscRootLast && first + blocks > kIscDiskFirst;
}

static bool padIscWritable(uint64_t first, uint64_t blocks)
{
    return __atomic_load_n(&gIscPublished, __ATOMIC_ACQUIRE) && blocks && first >= gIscWriteFirst &&
        first - gIscWriteFirst < gIscWriteBlocks && blocks <= gIscWriteBlocks - (first - gIscWriteFirst);
}
