// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// The first eight fields must all come from the same complete poll.
enum PadBatteryField { Online, Status, Present, Capacity, Voltage, Current, Charge, Temperature,
                       UsbVoltage, UsbCurrent, UsbLimit, Full, UsbMax, ChargerEnabled, Health, ChargeType,
                       AdapterType, DesignCapacity, FieldCount };
struct PadBatteryReading {
    uint32_t valid;
    int32_t value[FieldCount];
};
extern "C" bool opd2404_battery_update(const PadBatteryReading *);
void opd2404_smc_update(const PadBatteryReading &);
void opd2404_smc_publish();
