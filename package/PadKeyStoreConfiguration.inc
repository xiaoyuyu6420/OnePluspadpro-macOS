// SPDX-License-Identifier: BSD-2-Clause-Patent
        // macOS 26C5035r queries one bag handle and reads a DER dictionary.
        // The local unencrypted Data profile has no per-bag configuration.
        case 31: {
            if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount != 0 ||
                args->structureInputSize != 0 || args->structureInputDescriptor) {
                rc = kIOReturnBadArgument;
                break;
            }
            constexpr uint8_t emptyConfiguration[] = {0x31, 0x00}; // Empty DER SET.
            rc = writeOutput(args, emptyConfiguration, sizeof emptyConfiguration);
            break;
        }
