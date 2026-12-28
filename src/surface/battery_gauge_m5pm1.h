/**
 * @file battery_gauge_m5pm1.h
 * @brief The StickS3 battery gauge behind the BatteryGauge seam, reading the M5PM1 PMIC over I2C
 *        (ADR-0149, extending ADR-0091). Device-only.
 *
 * Unlike Esp32BatteryGauge (which samples an ADC pin), the StickS3 has no battery ADC pin: its M5PM1
 * PMIC (I2C 0x6E) measures the cell with its own ADC and exposes the result as a 2-byte little-endian
 * register at 0x22, already in millivolts. This gauge reads that register and forwards it as the raw
 * `pinMilliVolts` datum (§4 #40) — the PMIC reports the CELL voltage directly, so the board pairs this
 * gauge with an identity divider (batteryDividerPermille = 1000) and the pure BatteryModel scales 1:1.
 *
 * Depends on m5pm1PowerInit() having begun the Wire bus (SDA47/SCL48): both are StickS3-only and
 * power-init runs first in setup() (before the display, hence before any gauge read), so the bus is up
 * by the time read() is first called (ADR-0149).
 */
#pragma once

#ifndef UNIT_TEST

#include "surface/battery_gauge.h"

namespace sapper {

/// StickS3 I2C PMIC gauge: reads the M5PM1's cell-voltage register (0x22, LE mv) and reports it as the
/// raw pin datum. Always present (the PMIC is on-board); no board-profile pin, unlike Esp32BatteryGauge.
class M5Pm1BatteryGauge : public BatteryGauge {
public:
    BatteryReading read() override;
};

}  // namespace sapper

#endif  // UNIT_TEST
