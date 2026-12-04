// SPDX-License-Identifier: BSD-2-Clause-Patent
    IOReturn setAPIPowerState(unsigned long ordinal, IOService *) override
    {
        opd2404_note_gop_power_request(ordinal);
        if (ordinal > 1 || !logicalPM || !primary || !bootMapping)
            return kIOReturnUnsupported;
#ifndef OPD2404_DIRECT_GOP
        if (!ordinal) return kIOReturnUnsupported;
#endif
        auto *loop = getWorkLoop();
        if (!loop)
            return kIOReturnNotReady;
        return loop->runAction([](OSObject *owner, void *argument, void *, void *, void *) -> IOReturn {
            auto *display = static_cast<NativeLegacyDisplay *>(owner);
            const uint32_t on = argument != nullptr;
#ifdef OPD2404_DIRECT_GOP
            const bool wasBlanked = display->padBlanked;
            if (!on && !display->padBlankForSleep()) {
                native_legacy_pm_observed(5, kIOReturnNotReady, on);
                return kIOReturnNotReady;
            }
            if (on && wasBlanked && !display->padRevalidateWake()) {
                native_legacy_pm_observed(5, kIOReturnNotReady, on);
                return kIOReturnNotReady;
            }
#endif
            // Apply the scanout state before changing LED output.
            opd2404_note_gop_power_on(display);
            OriginalLegacyStateRequest state{0, on, 0, on, 1, {}};
            const IOReturn status = display->applyStateRequest(&state, false);
#ifdef OPD2404_DIRECT_GOP
            if (status == kIOReturnSuccess) {
#if PAD_BACKLIGHT_PM
                if (!opd2404_backlight_power(on)) {
                    if (!on) opd2404_gop_set_asleep(true);
                    native_legacy_pm_observed(5, kIOReturnNotReady, on);
                    return kIOReturnNotReady;
                }
#endif
                display->padBlanked = !on;
                opd2404_gop_set_asleep(!on);
                if (on && wasBlanked) display->kickSwapQueue();
            } else {
                display->padBlanked = wasBlanked;
                if (!on && !wasBlanked) display->kickSwapQueue();
            }
#endif
            native_legacy_pm_observed(5, status, on);
            return status;
        }, this, reinterpret_cast<void *>(ordinal));
    }
