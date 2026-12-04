// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace PadBacklightRange {
// The stock CSOT panel clamps lit brightness at step 2, which the KTZ8866 table maps to 135.
constexpr uint32_t kMinVisibleLevel = 135;
constexpr uint32_t kMaxLevel = 2047;

constexpr uint32_t clampVisible(uint32_t level) {
    return level < kMinVisibleLevel ? kMinVisibleLevel : level > kMaxLevel ? kMaxLevel : level;
}
}
