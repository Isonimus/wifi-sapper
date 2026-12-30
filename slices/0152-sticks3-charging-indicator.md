---
id: '0152'
title: "StickS3 charging indicator: a cyan battery-icon tint while the cell charges"
type: slice
status: accepted
date: 2026-12-30
supersedes: []
superseded_by: []
---

## Goal

Show on the StickS3 HUD whether the cell is charging, the deferred half of the battery indicator
(ADR-0091 and ADR-0149 shipped charge level only). This closes the LEDGER charging-state item
(`battery: charging-state detection`), whose register this slice locates: the M5PM1 reports a charge
bit at reg `0x12` bit 0 (low = charging). The decision it enacts (charging is a raw pass-through datum
on the seam, the model is not touched, shown as a colour tint) is ADR-0151.

## Definition of Done

- **Given** a StickS3 drawing its battery icon on the HUD
- **When** the cell is charging (on USB/VBUS)
- **Then** the battery icon's fill is cyan (the charging tint), and reverts to green/amber when
  unplugged

- **Given** a StickS3 running the hunt
- **When** the `[BATT]` diagnostic line is emitted
- **Then** it reads `[BATT] mv=<n> level=<name> charging=yes` while charging and `charging=no` when
  discharging, with no `[FATAL]`, and the line is emitted promptly on a plug/unplug change

- **Given** the pure `BatteryModel`, the four ADC boards, and a board with no charge sense
- **When** this slice ships
- **Then** the model is unchanged (charging bypasses it), an ADC board reports `charging=unknown` and
  renders exactly as before, and the native suite stays green

## Design

The M5PM1 (I2C `0x6E`) exposes a charge-status register at `0x12`, bit 0 low while charging (confirmed
against two independent M5PM1 drivers, both citing M5Unified's `Power_Class`; the live `[BATT]
charging=` line confirms it firsthand). The bus is already up from `m5pm1PowerInit` (ADR-0149).

**Reused:** the whole ADR-0091/-0149 battery path. The charging datum rides the existing `BatteryGauge`
seam as a new `BatteryReading::charge` field, read by the surface directly like `BatteryReading::present`
(so the pure `BatteryModel` and its tests are untouched: charging is a status, not a computed level).
`ScreenView` gains a `charging` bool folded by `ScreenToastSurface`, and `Esp32ScreenRenderer`'s existing
`batteryFillColor` picks the tint. No new seam, no new surface, no new pull-source.

**Not reused:** nothing new built beyond the field + a cyan branch; a bolt glyph was considered and
declined (the user chose a colour tint over a glyph, less draw code on the small icon).

**Charging decode location:** in the device `M5Pm1BatteryGauge` (device-specific, like the `0x22`
endianness), not the pure core. The `ChargeState` enum lives on the seam (`battery_gauge.h`); the
`chargeStateName` log helper lives in the pure `battery_model` beside `batteryLevelName`.

**Edge:** the tint shows only where segments are lit, so a Critical-and-charging cell (0 segments) shows
the red outline until charging lifts it to Low. Accepted (a bolt would have covered it, but the tint was
chosen).

## Verification

- Host: `test/test_screen_toast_surface` gains four cases: a charging reading tints the shown icon and
  feeds `batteryCharge()`, a discharging reading clears the tint, a charging reading on a hidden icon
  shows no tint, and `ScreenView::operator==` treats `charging` as part of equality (fail-before on the
  dropped comparison term — without it a charging transition never repaints). The pure `BatteryModel`
  tests are unchanged (charging bypasses the model, by construction).
- Device: `scripts/0092-battery-verify.mjs` (`npm run verify:battery`) against the StickS3 on
  `/dev/ttyACM0` — the machine-checkable half gates on a plausible `[BATT]` line (now carrying
  `charging=`) with no `[FATAL]`. The cyan tint on the panel is the photographic half, eyes-on, toggled
  by plugging/unplugging USB. Covers all three Definition-of-Done scenarios.

## As built

Shipped as designed. `BatteryReading` gained `ChargeState charge` (default `Unknown`);
`M5Pm1BatteryGauge` reads M5PM1 reg `0x12` bit 0 (`charging = !(reg & 0x01)`), a failed charge read
leaving it `Unknown` without failing the voltage read. `ScreenToastSurface` folds
`charging = batteryShown && charge == Charging` into `ScreenView::charging` (read directly like
`present`, compared in `operator==`); `Esp32ScreenRenderer::batteryFillColor` tints the fill cyan while
charging. The `[BATT]` line gained `charging=yes/no/unknown` (pure `chargeStateName`), emitted on a
charge-state change as well as a bucket change. The pure `BatteryModel` was not touched. ADR-0151
records the decision; §4 gained row #63; the LEDGER charging-state item is closed.

Verified on the StickS3 (`/dev/ttyACM0`) 2026-12-30: host `test/test_screen_toast_surface` gained four
cases (native 593/593); `npm run verify:battery` PASSED reading `[BATT] mv=3528 level=LOW charging=yes`
over the real seam with no `[FATAL]` (the cell had drained to LOW on battery between sessions and was
recharging on USB, so `charging=yes` is correct; artifacts/0092-battery.txt). The cyan tint on the panel
is the photographic half, eyes-on, toggled by USB plug/unplug. A blind adversarial correctness review
(Sonnet) found no defects.
