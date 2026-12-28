/**
 * @file m5stick_s3.h
 * @brief Board Profile for the M5Stack StickS3 (ESP32-S3-PICO-1, 8 MB flash, 8 MB quad PSRAM).
 *
 * The fifth board after the reference Cardputer, the M5StickC Plus2, the T-embed, and the CYD. It is a
 * merge of two already-proven arms and introduces no new capability (no new ADR): the S3 + PSRAM + native
 * USB side is the T-embed's (`BOARD_HAS_PSRAM` manifest-in-PSRAM-heap route, ADR-0080), and the 135x240
 * ST7789 small-sprite + two-button form factor is the M5StickC Plus2's (`LgfxDisplay` + `Esp32ScreenRenderer`,
 * `InputKind::Buttons` hold for Maintenance entry, ADR-0078). No new renderer, no new input kind.
 *
 * Chip/flash/PSRAM/USB were read off the physical device by esptool in download mode (2026-12-27, tethered
 * bring-up): ESP32-S3-PICO-1 rev v0.2, 8 MB XMC flash (eFuse quad), 8 MB AP Memory APS6404 PSRAM, native
 * USB-Serial/JTAG (/dev/ttyACM0). The pin map is M5's documented StickS3 pinout
 * (https://docs.m5stack.com/en/core/StickS3), not guessed from a retailer page (ADR-0002 §5); the ST7789
 * panel parameters live in `lgfx_m5stick_s3.h` and are seeded from the Cardputer/Plus2 135x240 glass, to be
 * CONFIRMED photographically on the physical panel (ADR-0041/0042).
 *
 * PSRAM is QUAD (QSPI) 3.3V APS6404, NOT the T-embed's OCTAL (OPI) 1.8V: measured `AP_3v3` + 8 MB identifies
 * the APS6404. Both are `BOARD_HAS_PSRAM`, but a different PSRAM mode. Our precompiled adv-libs ship a fixed
 * sdkconfig with PSRAM boot-init OFF (brought up by Arduino's late psramInit(), ADR-0080/ADR-0124), so
 * whether the quad PSRAM inits under those libs is the MEASURED gate: proven live on first boot by the
 * heap-caps accounting (like the T-embed's octal proof, slice-0081). Worst case it does not init and this
 * board drops to the no-PSRAM S3 Cardputer static-`.bss` path (which fits on an S3 by construction, ADR-0080):
 * that is a one-line change here (`hasPsram = false`) plus dropping `-DBOARD_HAS_PSRAM` from the env.
 *
 * Battery is read by the M5PM1 PMIC over I2C, with NO ADC divider pin (unlike the Plus2's GPIO38 tap), so
 * `batteryAdcPin = -1` and the HUD battery icon stays hidden (BatteryLevel::Unknown, ADR-0091); an I2C PMIC
 * gauge is deferred (LEDGER). The M5PM1 also holds the power rail on battery (the Plus2's GPIO4 latch job),
 * but it is an I2C init sequence, not a GPIO to assert HIGH, so `powerHoldPin = -1` here: tethered USB
 * bring-up is held up by VBUS and does not need it; a headless field appliance on battery does, so the M5PM1
 * I2C power-hold is a deferred second iteration (LEDGER, port from M5Unified).
 */
#pragma once

#include "config/board_profile.h"

namespace sapper {

inline constexpr BoardProfile kM5StickS3Profile = {
    .name = "M5Stack StickS3",
    .hasDisplay = true,
    .display = {.width = 240, .height = 135, .rotation = 1, .colorBits = 16},  // rotation 1 presents 240x135, like the Plus2
    .input = InputKind::Buttons,        // the side button, read as a hold (ADR-0078); no TCA8418 keyboard on this board
    .storage = StorageKind::LittleFs,   // no SD slot; recovered manifest + stores live on flash LittleFS
    .hasPsram = true,                   // 8 MB quad (QSPI 3.3V) APS6404; confirmed live on device by the heap-caps proof (ADR-0080) — the measured gate
    .led = LedKind::None,               // no status-LED GPIO documented (only the download-mode green LED); confirm on device
    .ledPin = -1,
    .batteryAdcPin = -1,                // PMIC-only: no ADC divider pin. The gauge is the I2C M5Pm1BatteryGauge
                                        // selected at compile time (ADR-0149), not the ADC Esp32BatteryGauge, so
                                        // batteryAdcPin stays -1 though the board DOES have a gauge.
    .batteryDividerPermille = 1000,     // identity: the M5PM1 reports the CELL voltage directly in mv, so the pure
                                        // BatteryModel scales 1:1 (ADR-0149). NOT an ADC resistor divider; do not set to 0.
    .lcdCs = 41, .lcdDc = 45, .lcdRst = 21, .lcdBl = 38,  // M5 StickS3 documented LCD pins
    .sdCs = -1, .sdMosi = -1, .sdMiso = -1, .sdClk = -1,  // no SD slot
    .bootButtonPin = 12,                // BtnB (G12) side button, active-low; the Maintenance-entry hold (ADR-0078). Measured on device
                                        // 2026-12-28 (INPUT_PULLUP GPIO scan): FRONT button -> G11 (BtnA), SIDE button -> G12 (BtnB), each
                                        // pulling clean to 0, matching M5Unified (bit0<-G11, bit1<-G12) and Zephyr ("Two user buttons G11,G12").
    // powerHoldPin defaults to -1: the M5PM1 PMIC holds the power rail over I2C, not a GPIO latch, so there
    // is no pin to assert HIGH here. USB/VBUS holds power for tethered bring-up; the I2C M5PM1 power-hold for
    // battery operation is a deferred second iteration (LEDGER, port from M5Unified).
};

}  // namespace sapper
