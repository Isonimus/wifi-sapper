---
id: '0150'
title: "StickS3 battery indicator via the M5PM1 I2C PMIC gauge"
type: slice
status: accepted
date: 2026-12-28
supersedes: []
superseded_by: []
---

## Goal

Light the battery indicator on the M5Stack StickS3, the one board whose battery is read by a PMIC over
I2C rather than an ADC pin. The board header (`m5stick_s3.h`) recorded this as the deferred "I2C M5PM1
gauge" with `batteryAdcPin = -1` and the icon hidden (`BatteryLevel::Unknown`); this slice implements
it. The decision it enacts (an I2C PMIC gauge reports cell voltage directly behind the ADR-0091 seam,
represented with an identity divider, selected at compile time, refining §4 #40) is ADR-0149. Voltage
only: charging-state detection (M5PM1 reg `0x12` bit 0) stays the deferred LEDGER item, matching
ADR-0091's "charge level only".

## Definition of Done

- **Given** a StickS3 build with the display wired
- **When** `hunt_loop` brings up the battery path
- **Then** it logs `[BATT] enabled` (not `disabled (no gauge)`), because the board has an I2C gauge
  despite `batteryAdcPin = -1`

- **Given** a StickS3 running on its cell with the M5PM1 brought up by `m5pm1PowerInit`
- **When** the battery heartbeat fires
- **Then** `[BATT] mv=<n> level=<name>` reports a plausible single-cell Li-ion voltage (roughly
  3300-4300 mV) and a matching bucket, with no `[FATAL]`, and the HUD shows a battery icon at that
  level

- **Given** the pure `BatteryModel` and the other four boards
- **When** this slice ships
- **Then** the native suite is unchanged (no model/seam edit) and the ADC boards build and behave
  byte-for-byte as before (the compile-time selection touches only the StickS3 path)

## Design

The M5PM1 PMIC (I2C `0x6E`, SDA47/SCL48) measures the cell with its own ADC and exposes it as a 2-byte
register at `0x22` low / `0x23` high, little-endian uint16, already in millivolts (ADR-0149 Context:
two independent M5PM1 drivers agree, both citing M5Unified's `Power_Class`; the live `[BATT] mv=`
reading confirms it firsthand). The bus is already begun by `m5pm1PowerInit` (it runs first in
`setup()`, for the LCD rail and power-hold), so the gauge reuses it.

**Reused:** the entire ADR-0091 battery stack. `BatteryGauge` (the seam), the pure `BatteryModel`
(scaling/bucketing/hysteresis), `ScreenToastSurface::setBatterySource`, and the `Esp32ScreenRenderer`
battery icon are all untouched. The new gauge returns the PMIC's cell mv as `pinMilliVolts`, and the
board carries an **identity divider** (`batteryDividerPermille = 1000`) so
`batteryCellMilliVolts(mv, 1000) == mv` and the model buckets the true cell voltage. This is "a new
gauge plus board data" exactly as ADR-0091 framed a port.

**Not reused:** `Esp32BatteryGauge` (it is an ADC reader keyed on `batteryAdcPin`; the StickS3 has no
ADC pin). A new device-only `M5Pm1BatteryGauge : BatteryGauge` reads reg `0x22` LE over `Wire`.

**Selection:** compile-time, inlined at the two `hunt_loop` sites (gauge construction and the enable
gate), the ADR-0002 capability layer. `SAPPER_BOARD_M5STICK_S3` picks `M5Pm1BatteryGauge` and marks
the board as having a gauge (so the `batteryAdcPin < 0 => no gauge` branch does not fire for it). This
is the *second* gauge, so it is inlined, not abstracted behind a header (rule of three; the shared
selection header is deferred to a third gauge), matching how ADR-0080/0082 inline the manifest
placement at two sites.

Not considered for reuse elsewhere: no change to `board_profile.h` beyond the StickS3's own data (the
seam already carries everything). The gauge's dependency on `m5pm1PowerInit` having begun `Wire` is
documented at the gauge; it holds by construction because both are StickS3-only and power-init runs
before the display (hence before any gauge read).

## Verification

- Host: no new unit test. The pure `BatteryModel` is unchanged, and its host tests
  (`test/test_battery_model`, `test/test_screen_toast_surface`) already cover scaling (including the
  identity 1:1 case by construction), bucketing, hysteresis, and the throttle. The new code is
  device-only I2C glue (read `0x22` LE, forward the raw mv), which has no host seam to assert, exactly
  as `Esp32BatteryGauge` is device-only (`#ifndef UNIT_TEST`). Adding a host test here would test the
  Arduino `Wire` mock, not the policy.
- Device (the proof): `scripts/0092-battery-verify.mjs` (`npm run verify:battery`) against the StickS3
  on `/dev/ttyACM0` — the machine-checkable half gates on a plausible `[BATT] mv=` line with no
  `[FATAL]`. The battery icon on the HUD is the photographic half, eyes-on on the panel (the ADR-0091
  device-glue pattern, §4 #40). Covers all three Definition-of-Done scenarios: `[BATT] enabled`, the
  plausible `mv=/level=` line plus icon, and (by the native suite staying green and the four ADC envs
  building unchanged) the no-regression scenario.

## As built

Shipped as designed. `M5Pm1BatteryGauge` (`surface/battery_gauge_m5pm1.{h,cpp}`, device-only) reads the
M5PM1's `0x22` little-endian uint16 over the `Wire` bus `m5pm1PowerInit` begins, and forwards it as the
raw `pinMilliVolts`. The StickS3 board profile carries `batteryDividerPermille = 1000` (identity) with
`batteryAdcPin = -1`; the gauge type and the board's gauge-presence are compile-time selected
(`SAPPER_BOARD_M5STICK_S3`) inlined at the two `hunt_loop` sites. The pure `BatteryModel` and seam were
not touched. ADR-0149 records the decision; §4 gained row #62 and a "Refined by" note on #40.

Verified on the StickS3 (`/dev/ttyACM0`) 2026-12-28: a clean build flashed and booted into the hunt
(steady injector heartbeats, no `[FATAL]`), and `npm run verify:battery` PASSED reading the battery over
the real seam: `[BATT] mv=4172 level=FULL` (a plausible fully-charged single Li-ion cell on USB, the
firsthand confirmation of the `0x22` register and conversion; artifacts/0092-battery.txt). All three
Definition-of-Done scenarios met: the gauge enabled despite `batteryAdcPin = -1`, the `mv=/level=` line
read a plausible voltage with no `[FATAL]`, and the native suite (590/590) plus the four ADC envs built
unchanged. The HUD battery-icon fill is the photographic half, eyes-on on the panel (§4 #40). A blind
adversarial correctness review (Sonnet) found no defects.
