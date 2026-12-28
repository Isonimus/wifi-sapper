/**
 * @file m5pm1_power.h
 * @brief M5StickS3 M5PM1 PMIC bring-up: enable the LCD power rail and latch the power-hold.
 *
 * The StickS3's LCD (ST7789P3) and its backlight are powered through the on-board M5PM1 PMIC's L3B rail
 * (gated by the PMIC's GPIO2 / "PYG2" output over I2C), not a plain GPIO like the M5StickC Plus2's panel.
 * Until that rail is switched on, the panel stays black even though LovyanGFX initialises and drives the
 * GPIO38 backlight PWM to full (the backlight is on the dead rail). This must run in `setup()` before the
 * display is brought up. The same init also sets the PMIC power-hold (register 0x07), so the device stays
 * powered on battery the way the Plus2's GPIO4 latch does (ADR-0002 board power-hold fact, generalised to
 * an I2C PMIC) — one sequence covers both the display rail and battery operation.
 *
 * Device-only: pulls `<Wire.h>`, so it is excluded from the native lane (like the panel config classes).
 */
#pragma once

namespace sapper {

/// Bring up the M5PM1 PMIC on the StickS3: enable the LCD/peripheral L3B rail (PYG2 high) and latch the
/// power-hold. Idempotent; call once in setup() before the panel is used.
void m5pm1PowerInit();

}  // namespace sapper
