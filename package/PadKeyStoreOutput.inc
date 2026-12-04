// SPDX-License-Identifier: BSD-2-Clause-Patent
    if (auto *descriptor = args->structureOutputDescriptor) {
        if (n > descriptor->getLength())
            return kIOReturnNoSpace;
        // IOUserClient gives the method an unprepared user output descriptor.
        const IOReturn prepared = descriptor->prepare();
        if (prepared != kIOReturnSuccess)
            return prepared;
        const size_t written = descriptor->writeBytes(0, data, n);
        const IOReturn completed = descriptor->complete();
        if (written != n)
            return kIOReturnIOError;
        if (completed != kIOReturnSuccess)
            return completed;
        args->structureOutputDescriptorSize = static_cast<uint32_t>(n);
        return kIOReturnSuccess;
    }
