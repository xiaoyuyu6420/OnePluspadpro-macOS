// SPDX-License-Identifier: BSD-2-Clause-Patent
            // On macOS, MobileKeyBag passes device_keybag_handle (-3) or
            // system_keybag_handle (0) for device state queries, and -uid
            // (e.g. -501) for per-user SEP keybag queries. This board has no
            // per-user SEP keybags; returning kIOReturnNotFound (0xe00002f0,
            // which MobileKeyBag maps to -8 and LocalAuthentication maps to
            // LACKeyBagStateNotFound) lets coreauthd verify user passwords via
            // OpenDirectory instead of reporting a disabled/empty user keybag.
            static_assert(kIOReturnNotFound == static_cast<IOReturn>(0xe00002f0),
                          "MobileKeyBag maps kIOReturnNotFound (0xe00002f0) to -8");
            if (args->scalarInputCount == 1 && args->scalarInput) {
                const int32_t handle = static_cast<int32_t>(args->scalarInput[0]);
                if (handle != 0 && handle != -2 && handle != -3) {
                    rc = kIOReturnNotFound;
                    break;
                }
            }
