// SPDX-License-Identifier: BSD-2-Clause-Patent
    IOReturn getDigitalModeBlock(task_t, uint32_t block, uint32_t offset,
        const uint64_t *, uint32_t parameterCount, uint8_t *output, size_t length) const override
    {
        // macOS IOMobileFramebufferGetDigitalOutMode uses the fixed 44-byte block 65.
        if (block != 65)
            return kIOReturnUnsupported;
        uint32_t mode[11] = {0, kDisplayColorID, kDisplayTimingID};
        if (offset != 0 || parameterCount != 0 || !output || length != sizeof mode)
            return kIOReturnBadArgument;
        if (!primary || !bootMapping)
            return kIOReturnNotReady;
        memcpy(output, mode, sizeof mode);
        return kIOReturnSuccess;
    }
