---
id: '0149'
title: "An I2C PMIC battery gauge reports cell voltage directly behind the ADR-0091 seam"
type: architecture
status: accepted
date: 2026-12-28
supersedes: []
superseded_by: []
---

## Context

ADR-0091 (§4 #40) put battery *interpretation* (divider scaling, charge bucketing, hysteresis) in
the pure `BatteryModel` and kept the `BatteryGauge` seam dumb: it forwards one raw datum,
`pinMilliVolts`, documented as "the Arduino core's calibrated voltage AT THE PIN (post
ADC-calibration, pre divider)", and the model multiplies by the board's `batteryDividerPermille` to
recover the cell voltage. Every gauge so far is `Esp32BatteryGauge`, an ADC reader: it calls
`analogReadMilliVolts(profile_.batteryAdcPin)` and the resistor divider on the board is the ratio the
model undoes. §4 #40 therefore ties "this board has a gauge" to `batteryAdcPin >= 0` (and reports
`BatteryLevel::Unknown` when the pin is absent *or* the divider is uncalibrated), which was exact
while every gauge was an ADC pin.

The M5Stack StickS3 breaks that one-to-one shape. Its battery is not on an ADC pin at all: the
on-board M5PM1 PMIC (I2C `0x6E`, SDA47/SCL48, already brought up by `m5pm1PowerInit` for the LCD rail
and power-hold) measures the cell with its own ADC and exposes the result as a 2-byte register at
`0x22` (low) / `0x23` (high), little-endian, already in **millivolts** (confirmed against two
independent third-party M5PM1 drivers, both citing M5Unified's `Power_Class` as upstream; the live
`[BATT] mv=` reading on the device is the final confirmation). So the StickS3 has `batteryAdcPin = -1`
yet a perfectly good gauge, and the datum it yields is already the cell voltage, not a pre-divider pin
voltage. Under §4 #40 as written the board reports `[BATT] disabled (no gauge)` and hides the icon,
which is wrong: the gauge exists, it just is not an ADC pin.

ADR-0091 already anticipated new gauges ("porting to a new board is a new gauge plus board data, never
new policy"). What it did not anticipate is a gauge whose raw datum is the cell voltage directly, and
a board whose gauge presence is not decided by `batteryAdcPin`. Those are the two small facts this ADR
settles so the pure model stays untouched and a future reader does not "fix" the identity divider.

## Decision

A board may back the `BatteryGauge` seam with an **I2C PMIC gauge** instead of an ADC pin. For the
StickS3, `M5Pm1BatteryGauge` (device-only, like `Esp32BatteryGauge`) reads the M5PM1's `0x22`
little-endian uint16 over the `Wire` bus `m5pm1PowerInit` already began, and returns it as
`BatteryReading{present = true, pinMilliVolts = <cell mv>}`.

Because the PMIC reports the **cell** voltage directly, there is no divider to undo. The board carries
an **identity divider** (`batteryDividerPermille = 1000`) so the pure `BatteryModel` scales 1:1
(`batteryCellMilliVolts(mv, 1000) == mv`) and its bucketing/hysteresis run on the true cell voltage.
`batteryAdcPin` stays `-1` (there genuinely is no ADC pin). The pure model and all its host tests are
**unchanged**: the datum is still a raw millivolt reading and the policy still lives in the core, so
this is a new gauge plus board data exactly as ADR-0091 framed a port, not new policy.

The gauge *type* and whether the board has a gauge are selected at **compile time** (the ADR-0002
capability layer, as the display renderer and manifest placement are): `SAPPER_BOARD_M5STICK_S3`
selects `M5Pm1BatteryGauge` and treats the board as having a gauge. This is the second gauge, not the
third, so the selection is inlined at its two `hunt_loop` sites (construction and the enable gate)
rather than abstracted behind a new header, for the same reason ADR-0080/0082 inline the manifest
placement at two sites (rule of three; a shared selection header is deferred to a third gauge).

This **refines §4 #40** without superseding it: #40's "`batteryAdcPin >= 0` means a gauge, else
Unknown" is the rule for the *ADC* gauge (`Esp32BatteryGauge` still returns `present = false` when
`batteryAdcPin < 0`); board-level gauge presence is now a compile-time selection, so an I2C board with
`batteryAdcPin < 0` can still have a present gauge. The uncalibrated-divider path is unchanged: an
identity divider is a nonzero divider, so it buckets; only a genuinely uncalibrated board (divider 0)
still reports Unknown.

Scope is **voltage only**. The M5PM1 also exposes charging state (reg `0x12` bit 0, low = charging),
but that stays the deferred LEDGER charging-indicator item, matching ADR-0091's "charge level only,
not whether it is charging". The power-hold half (`0x07`) is already set by `m5pm1PowerInit`, so no
new power work ships here.

## Consequences

- The StickS3 shows a battery icon and logs a real `[BATT] mv=<cell> level=<name>` line, driven by
  the same pure model the ADC boards use. A future reader must not "fix" the `batteryDividerPermille =
  1000` to 0 or remove it (it is the identity that makes the PMIC's already-cell voltage pass through
  the model unscaled), nor restore the `batteryAdcPin < 0 => no gauge` assumption for a board the
  compile-time selection gives an I2C gauge.
- The seam and the pure `BatteryModel` are untouched, so the native suite is unaffected by
  construction. The new gauge is device-only I2C glue (reads `0x22` LE, forwards the raw mv), verified
  on air by `scripts/0092-battery-verify.mjs` (the `[BATT]` line, no `[FATAL]`) and photographically
  by the HUD icon, exactly as `Esp32BatteryGauge` is (§4 #40's device-glue half).
- `M5Pm1BatteryGauge` depends on `m5pm1PowerInit` having begun the `Wire` bus. Both are StickS3-only
  and power-init runs first in `setup()` (before the display, hence before the gauge is ever read), so
  the dependency holds by construction; it is documented at the gauge so a future reorder does not
  silently break the read.
- Reading the M5PM1 registers directly (rather than through M5Unified's state machine) is safe here
  because the read is a passive 2-byte register fetch on the app task, throttled, long after boot and
  after `m5pm1PowerInit` has configured the chip: it touches none of the power-sequencing registers.
- Charging-state detection (reg `0x12`) remains deferred (LEDGER), now with its register located.
