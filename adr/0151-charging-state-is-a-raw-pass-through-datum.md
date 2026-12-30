---
id: '0151'
title: "Charging state is a raw pass-through datum on the battery seam, shown as an icon tint"
type: architecture
status: accepted
date: 2026-12-30
supersedes: []
superseded_by: []
---

## Context

ADR-0091 (§4 #40) split the battery peripheral into a dumb `BatteryGauge` seam (forwarding the raw
calibrated millivolts) and a pure `BatteryModel` that does the interpretation (divider scaling, charge
bucketing, hysteresis). ADR-0149 (§4 #62) added a second gauge kind, the StickS3's `M5Pm1BatteryGauge`,
which reads the cell voltage from the M5PM1 PMIC over I2C. Both ADRs scoped the HUD to the **charge
level only**, deferring "is the cell charging" (LEDGER). The StickS3 is the one board that can answer
it: the M5PM1 reports a charge-status bit the ADC boards have no equivalent of.

The question this ADR settles: where does charging state live, given #40's raw-datum discipline? The
charging bit (M5PM1 reg `0x12` bit 0, low = charging) is a **raw hardware status**, not a computed
quantity. It is unlike the voltage, which the model must scale and bucket and hysteresis-smooth; there
is nothing to compute from a boolean. Routing it through `BatteryModel` would mean adding a charge
parameter and a struct return to a model whose whole job is arithmetic the charge bit does not need,
bloating the pure core for no interpretation. The gauge already forwards one raw status the surface
reads directly without the model: `BatteryReading::present` (the surface checks it in `sampleBattery`
to decide whether to show the icon at all).

## Decision

Charging state is a **raw pass-through datum**, forwarded by the gauge like `present` and read by the
surface directly, never computed in `BatteryModel`.

- `BatteryReading` gains `ChargeState charge` (`Unknown` / `Discharging` / `Charging`, default
  `Unknown`). A charge-sensing gauge sets it; a gauge with no charge sense (every ADC board, via
  `Esp32BatteryGauge`, which is unchanged) leaves it `Unknown`. The StickS3's `M5Pm1BatteryGauge`
  reads reg `0x12` bit 0 (`charging = !(reg & 0x01)`), and a failed charge-register read leaves the
  datum `Unknown` without failing the voltage reading (the level still shows).
- `ScreenToastSurface::sampleBattery` captures `reading.charge` (cleared to `Unknown` when the reading
  is absent) and folds `charging = batteryShown && charge == Charging` into a new `ScreenView::charging`
  bool. The pure `BatteryModel` is **not touched**: it keeps computing only the level.
- `ScreenView::operator==` compares `charging`, so a plug/unplug transition repaints the icon; it is a
  boolean, so a steady charging state forces no redraw (the ADR-0025 edge-render discipline, the same
  reason the RSSI/battery buckets are edge-compared).
- The renderer shows charging as a **colour tint**: `Esp32ScreenRenderer::batteryFillColor` returns
  cyan while charging, overriding the level colour (green/amber), with red still reserved for the
  Critical outline. No glyph: a bolt overlay was considered and declined for a tint (less draw code on
  the small icon). The tint shows only where there are lit segments, so a Critical-and-charging cell
  (zero segments) shows the red outline until charging lifts it to Low, an accepted edge.
- The device `[BATT]` diagnostic gains `charging=yes/no/unknown` (via a pure `chargeStateName` beside
  `batteryLevelName`), and the hunt loop emits the line on a charge-state change as well as a bucket
  change, so a plug/unplug is observed promptly, not only on the slow heartbeat.

## Consequences

- Only the StickS3 shows a charging state today; every ADC board reports `Unknown` and renders exactly
  as before (byte-for-byte, the gauge returns the default). A future charge-sensing board (a PMIC or
  charge IC) reuses the datum the same way, with no model change.
- The host-testable surface behaviour is covered in `test/test_screen_toast_surface`: a charging
  reading tints the shown icon and feeds the getter, a discharging reading clears it, a charging
  reading on a hidden icon shows no tint, and `ScreenView::operator==` treats charging as part of
  equality (fail-before on the dropped comparison term). The reg `0x12` read is device-only I2C glue
  like the `0x22` voltage read (ADR-0149), verified on air by `verify:battery` and photographically on
  the panel.
- This extends ADR-0091 and ADR-0149; it supersedes neither. It refines the seam's raw-datum discipline
  to a second datum (status, not voltage), and a future reader must not move the charging decode into
  `BatteryModel` (the pointless-computation regression) nor key the tint on anything but the raw
  `charge` status.
- Charging **current**/percentage is still not shown (the flat-curve false-precision reason of ADR-0091
  stands); only the charging/not-charging state is.
