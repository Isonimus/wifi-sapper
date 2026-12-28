/**
 * @file battery_gauge_m5pm1.cpp
 * @brief Implementation of the StickS3 M5PM1 I2C battery gauge (ADR-0149). Device-only.
 */
#include "surface/battery_gauge_m5pm1.h"

#ifndef UNIT_TEST

#include <Arduino.h>
#include <Wire.h>

namespace sapper {
namespace {

constexpr uint8_t kM5Pm1Addr = 0x6E;    // 7-bit I2C address (same chip m5pm1_power.cpp configures).
constexpr uint8_t kRegVbatLow = 0x22;   // battery cell voltage, 2 bytes little-endian, in millivolts.

}  // namespace

BatteryReading M5Pm1BatteryGauge::read() {
    // Point the PMIC at its VBAT register, then read two bytes (low at 0x22, high at 0x23). The Wire bus
    // was begun by m5pm1PowerInit() in setup() (ADR-0149), so there is no begin() here.
    Wire.beginTransmission(kM5Pm1Addr);
    Wire.write(kRegVbatLow);
    if (Wire.endTransmission(false) != 0) return {};  // NAK/bus error: report no reading (icon hidden),
                                                      // a cosmetic degradation like an absent gauge, not a
                                                      // swallowed invariant break (§4 #40 / #24 sibling).
    if (Wire.requestFrom(static_cast<int>(kM5Pm1Addr), 2) != 2) return {};

    const uint8_t low = static_cast<uint8_t>(Wire.read());
    const uint8_t high = static_cast<uint8_t>(Wire.read());

    BatteryReading reading;
    reading.present = true;
    // The PMIC reports the cell voltage directly in mv, so this raw datum is the cell voltage; the board's
    // identity divider (1000) makes the pure model pass it through unscaled (ADR-0149).
    reading.pinMilliVolts = static_cast<uint16_t>(low | (static_cast<uint16_t>(high) << 8));
    return reading;
}

}  // namespace sapper

#endif  // UNIT_TEST
