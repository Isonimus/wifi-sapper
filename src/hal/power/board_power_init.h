/**
 * @file board_power_init.h
 * @brief Compile-time selection of the active board's power bring-up (ADR-0002 capability model).
 *
 * Mirrors `ActiveLgfxPanel` (lgfx_panel_select.h): the one `SAPPER_BOARD_*` flag picks the board's power
 * init. Most boards need none here — the simple GPIO power-latch (`BoardProfile.powerHoldPin`) is asserted
 * directly in `setup()` and covers the M5StickC Plus2 / T-embed. The StickS3's LCD rail and power-hold are
 * instead an I2C PMIC sequence (M5PM1), too rich for the single-pin latch, so it gets a real init step that
 * must run before the panel is used. A board without a power init resolves to a no-op, so `setup()` calls
 * `boardPowerInit()` unconditionally without branching on board identity.
 */
#pragma once

#if defined(SAPPER_BOARD_M5STICK_S3)
#include "hal/power/m5pm1_power.h"
namespace sapper {
inline void boardPowerInit() { m5pm1PowerInit(); }
}  // namespace sapper
#else
namespace sapper {
inline void boardPowerInit() {}  // no PMIC/power bring-up needed on this board
}  // namespace sapper
#endif
