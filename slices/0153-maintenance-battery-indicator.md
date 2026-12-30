---
id: '0153'
title: "Maintenance-screen battery indicator"
type: slice
status: accepted
date: 2026-12-30
supersedes: []
superseded_by: []
---

## Goal

Surface the battery level (and, on a charge-sensing board, the charging state) on the on-device
Maintenance panel, so an operator physically holding a suspended unit sees how much power is left.
Closes LEDGER "battery on the Maintenance screen" (slice-0092 put the gauge on the live hunt HUD only;
the Maintenance phase is a separate loop, `runMaintenance`, with its own one-shot panel draw that never
showed it). Scoped to the **on-device panel only**: the operator holding the unit looks at its screen,
and that surface takes no net-layer change. The HTML dashboard served over the Maintenance SoftAP is left
without it (a deliberate scope line, not an oversight: adding it there means a `DashboardStats` field, its
host tests, and a gauge read injected into the `net`/portal layer, none of which serves the
holding-the-unit case this slice is for).

## Definition of Done

- **Given** a battery-equipped unit parked in Maintenance (e.g. the StickS3)
- **When** the Maintenance panel draws
- **Then** it shows a "Battery: <LEVEL>" line below the recovered-count line (with a " (charging)" suffix
  while charging), coloured red at Critical (even while charging, so the warning is never lost), cyan while
  charging otherwise, amber at Low, else green, and the `[MAINT]` serial banner reports
  `batt=<level> charging=<yes|no|unknown>`.

- **Given** the unit stays parked while its cell charge changes (discharge, or plug/unplug of USB)
- **When** the battery refresh tick fires (every `kMaintBatteryRefreshMs`)
- **Then** the panel line repaints to the new level/colour without the operator power-cycling, and a
  stale snapshot is never left on screen for the length of a park.

- **Given** a board with no usable gauge (no ADC pin and not the I2C-PMIC board, or an ADC pin with an
  uncalibrated divider of 0)
- **When** the Maintenance panel draws
- **Then** no battery line is shown (the connection-block visual gap is preserved), the periodic read is
  skipped, and `[MAINT]` reports `batt=n/a charging=n/a`, never a guessed level.

## Design

**Where.** The on-device panel is `drawMaintenanceScreen()` (`main.cpp`), drawn once at Maintenance entry;
the serve loop in `runMaintenance()` only handles HTTP and never repainted it. The battery line takes body
**slot 3**, which was an intentional blank gap between the connection block and the "power-cycle" hint: on
a gauge board the gap becomes the battery line, on a gaugeless board the gap is preserved (the line is
simply not drawn). Slot 3's bottom is 96 px on the compact 240x135 tier (`kGlyphH=8`, `bodyTop=43`,
`lineGap=15`), well inside the panel, and the "power-cycle" hint stays at slot 4 unchanged, so no boot-face
`static_assert` moves.

**Gauge access.** `runMaintenance()` (in `main.cpp`) cannot reach `hunt_loop.cpp`'s file-scope
`g_batteryGauge`, so it constructs its own gauge. The compile-time gauge selection
(`M5Pm1BatteryGauge` on the StickS3, else `Esp32BatteryGauge(kActiveBoard)`) is **inlined** here, mirroring
the hunt-loop sites (ADR-0149) and this very function's own manifest placement (ADR-0080/0082). This is
deliberate and precedent-backed: ADR-0082 defers the rule-of-three helper to a third *buffer type*, not a
third *site*, and ADR-0149 defers the shared gauge-selection header to a third *gauge type*, not a third
site. There are still only two gauge types, so a third selection site does not cross that line; a shared
`activeBatteryGauge()` accessor was considered and rejected as the speculative abstraction those ADRs
already decided against (global quality-bar §3). Hunt and Maintenance are mutually-exclusive boot phases,
so the second gauge instance is never live at the same time as the hunt's.

The read reuses the host-tested pure `BatteryModel`: `batteryLevel(reading, kActiveBoard.batteryDividerPermille,
previous)` scales/buckets/hystereses exactly as the HUD does, so an absent reading yields
`BatteryLevel::Unknown` and the line is hidden (measure-don't-estimate, §4 #40). A board whose divider is
uncalibrated (0) is gated out up front (`kBatteryDisplayable = has-gauge AND divider != 0`), mirroring the
hunt-loop gate (hunt_loop.cpp): the periodic read is skipped and `[MAINT]` reports `n/a`, rather than
sampling every tick only for `batteryLevel()` to force `Unknown` and hide the line anyway. The I2C PMIC
gauge needs the `Wire` bus, which `setup()` already brought up via `boardPowerInit()` before the Maintenance
branch, so no new bus init is added. Charging state is the raw `BatteryReading::charge` pass-through datum
(ADR-0151), read directly, never routed through `BatteryModel`.

**Freshness.** The panel line is **live-refreshed**: the serve loop re-reads the gauge every
`kMaintBatteryRefreshMs` (10 s) and repaints only when the displayed level or charge changed, so a unit
picked up after a long park shows current power rather than an entry-time snapshot (which could be badly
stale, especially while charging). Repaint calls `drawMaintenanceScreen()` again; every battery-capable
board is sprite-backed (`LgfxDisplay`), so a full redraw is flicker-free (the direct-panel CYD has no
battery gauge, so its region-repaint discipline is not engaged here). The refresh adds a few ms every 10 s
to a loop that otherwise `delay(5)`s between HTTP polls: negligible, and it never pauses the serve or the
no-activity backstop.

**Colour.** A small local picker maps level/charge to the panel palette, the Maintenance-panel sibling of
the HUD's `batteryFillColor` (ADR-0151). Critical wins the colour even while charging (red), because the
panel line is a single colour and §4 #63 keeps red for Critical until charging lifts the cell to Low (the
HUD does it with a persistent red outline under the cyan fill; the text line has no outline, so Critical
must take the whole colour, and the " (charging)" text suffix still conveys the charge state). Charging then
tints the non-critical levels cyan like the HUD fill; otherwise Low is amber and the rest green. Duplicated
at two sites, which the rule of three permits (§3); both are device draw code proven photographically, like
every other battery row (§4 #40/#62/#63).

**Considered and not reused.** The HUD's `ScreenToastSurface`/`ScreenView` battery path was *not* reused:
it is the live-hunt event-driven render pipeline (snapshot source, sample throttle, `operator==` edge
render), far heavier than a parked panel needs, and it is wired only inside `hunt_loop`. The Maintenance
panel is a one-shot IDisplay draw with a slow refresh, so it reads the gauge directly through the pure
model, the same way `drawMaintenanceScreen` already reads the manifest count directly.

## Verification

Host tests: none new. The battery read composes the already-host-tested pure `BatteryModel`
(test/test_battery_model: divider scaling, bucket boundaries, hysteresis, absent/uncalibrated -> Unknown)
and the raw `charge` datum (ADR-0151). The compile-time gauge selection and the panel draw are device-only
glue with no pure logic to assert, exactly as the HUD gauge wiring (§4 #40) and the `batteryFillColor`
tint (§4 #63) are review-only + photographic.

- scripts/0040-maintenance-verify.mjs (`verify:maintenance`, already wired in package.json): the
  error-gate half (no `[FATAL]`, the SoftAP serves) still covers the Maintenance boot path, and the
  `[MAINT] ... batt=<level> charging=<...>` banner is the machine-checkable marker that the gauge read ran
  and reported a plausible state.
- Photographic (the operator's to run on a provisioned StickS3, like every battery/HUD row, §4
  #22/#40/#62/#63): the "Battery: <LEVEL>" line shows below the recovered count in the expected colour, and
  plugging/unplugging USB flips it to/from the cyan charging colour at the next refresh tick without a
  power-cycle.

## As built

Shipped as designed. `drawMaintenanceScreen()` gained `BatteryLevel`/`ChargeState` parameters and the
slot-3 battery line (hidden when the level is Unknown, preserving the gap). `runMaintenance()` inlines the
compile-time gauge selection, gates display on a usable gauge (`kBatteryDisplayable`: a gauge present AND a
non-zero divider, matching the hunt-loop gate), reads through the pure `BatteryModel` with cross-refresh
hysteresis, draws the line at entry, live-refreshes it every 10 s on a change, and extends the `[MAINT]`
banner with `batt=`/`charging=` (`n/a` when not displayable). The colour picker keeps red for Critical even
while charging (§4 #63). No new ADR: the slice applies the existing battery seam (ADR-0091), the I2C PMIC
gauge (ADR-0149), and the charging-datum discipline (ADR-0151) to a second surface. No new §4 invariant.
Checks: native suite green (593, no new host tests, the battery read is already covered by
test/test_battery_model), lint green, cppcheck clean, the StickS3 (PMIC branch) and Cardputer (ADC branch)
compile, and blind adversarial correctness review clean (no defects; two consistency notes folded in). On
a provisioned StickS3, `verify:maintenance` PASSed with the machine-checkable marker
`[MAINT] ssid=Sapper-Maint-XXXX url=http://192.168.4.1/ recovered=34 batt=HIGH charging=yes` (phase=maintenance,
no `[FATAL]`), and the panel showed `Battery: HIGH (charging)` in cyan below the recovered count, toggling
correctly to green on unplug and back to cyan on replug at the refresh tick (eyes-on confirmed 2026-12-30).
README and CHANGELOG updated in the same change. A follow-up (battery on the SoftAP-served HTML dashboard,
deliberately out of scope here) was logged in LEDGER.
