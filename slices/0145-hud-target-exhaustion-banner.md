---
id: '0145'
title: "HUD target-exhaustion warning banner"
type: slice
status: accepted
date: 2026-12-28
supersedes: []
superseded_by: []
---

## Goal

When a discovery sweep yields **zero eligible targets** (every discovered AP is
open/cracked/submitted, or every one is in exponential-backoff cooldown), the engine
correctly sits in endless re-discovery (ADR-0028/-0030/-0130). To an operator holding the
unit this is indistinguishable from a hang: the HUD shows a silent SCAN line forever with
no indication of *why*. This was diagnosed on-device 2026-12-28 (StickS3, tethered): a
four-AP neighbourhood all cracked/submitted produced `eligible=0` every cycle and looked
like a stuck board, when in fact the appliance had simply run out of work.

This slice surfaces that state. The engine exposes a cosmetic `targetsExhausted` bool on
the ADR-0033 `HuntSnapshot` pull seam (never a bus fact, §4 #18); the pure
`ScreenToastSurface` debounces it so a single transient empty sweep does not flash the
banner, and folds it into `ScreenView::huntExhausted`; both renderers (ADR-0086) draw a
warning-coloured "no targets" note on the SCAN line, in the body region (never occluding
the armed-TX header chips, ADR-0116 clause d). Closes the `[feature] HUD target-exhaustion
indicator` LEDGER item.

## Definition of Done

- **Given** a frozen target pool in which every discovered AP is hard-filtered
  (open/cracked/submitted) or in cooldown
- **When** `doStartCapturing` finds no eligible candidate and falls through to
  re-discovery
- **Then** `huntSnapshot().targetsExhausted` is `true`

- **Given** a target pool with at least one eligible, uncooled AP that has merely already
  been attempted this enumeration cycle
- **When** the cycle finishes attempting every AP and `doStartCapturing` falls through to
  re-discovery
- **Then** `huntSnapshot().targetsExhausted` is `false` (normal end-of-cycle re-discovery
  is not exhaustion), and it is also `false` the moment a target is successfully selected

- **Given** a `HuntSnapshotSource` that reports `targetsExhausted = true`
- **When** the surface has observed it continuously for at least
  `kExhaustionDebounceMs`
- **Then** `ScreenView::huntExhausted` becomes `true`; a shorter transient leaves it
  `false`, and a return to `targetsExhausted = false` clears it immediately

## Design

**Where exhaustion is decided.** `HuntEngine::doStartCapturing` is the one site that owns
cycle exhaustion: it loops picking the maximum-scoring eligible candidate and, when none
remain, falls through to `doEnterDiscovering` (hunt_engine.cpp). But that fall-through
fires in two distinct cases: (1) genuine exhaustion, where every discovered AP is
hard-filtered or cooled; and (2) ordinary end-of-cycle cycling, where eligible APs exist
but all carry their per-sweep `attemptedThisCycle_` mark. Only (1) is what the operator
needs told. The two are told apart by re-scanning the pool **ignoring**
`attemptedThisCycle_`: count APs that pass the hard pre-filters (open ADR-0063, cracked
gate B ADR-0061, submitted gate C ADR-0065) and are not in cooldown (ADR-0130). If that
count is zero while `targetCount_ > 0`, it is exhaustion. This reuses the exact same
predicates the selection loop applies (one shared private helper
`isSelectable(ap, nowMs)`), so the two can never drift — the DRY the rule of three asks
for at the second instance of an identical, growing filter contract (global §3; the same
reasoning as ADR-0114).

`targetsExhausted_` is a plain engine member, set at the fall-through (to the computed
bool) and cleared to `false` on the successful-selection return path. It is read on the app
task in `huntSnapshot()` with no clock needed (the cooldown comparison that needs `nowMs`
happens where it is set, in `doStartCapturing(nowMs)`), so the snapshot stays the
clock-free cosmetic POD read it is today (ADR-0033 #3). During the Discovering phase the
member simply retains its last value; a steady-exhausted neighbourhood re-enters
`doStartCapturing` every ~4 s sweep and re-affirms `true`, so the bool is stable across the
exhausted loop, which is what the surface debounce relies on.

**Where debounce lives.** In the surface, not the engine: debounce is HUD policy, so it
belongs in the pure `ScreenToastSurface` where it is host-tested with a fake clock, beside
the toast-hold and heartbeat timing. The engine exposes the raw per-cycle bool; the surface
tracks an `exhaustedSinceMs_` anchor in `render(nowMs)` (which already holds the clock),
raising `ScreenView::huntExhausted` only once `nowMs - exhaustedSinceMs_ >=
kExhaustionDebounceMs`. A drop back to not-exhausted clears the anchor and the flag at once
(no linger). `kExhaustionDebounceMs` is an architecture-derived default (10 s, roughly two
to three empty discovery sweeps), tuning deferred (LEDGER), like the dwell/backoff/heartbeat
constants.

**View + render.** `ScreenView` gains `bool huntExhausted`, folded into `operator==` so a
steady exhausted state forces no redraw (ADR-0025 decision 2), the same edge-compare
discipline every other HUD field uses. The two renderers (`Esp32ScreenRenderer`,
`DirectPanelScreenRenderer`; ADR-0086 keeps them two) draw a warning-coloured short note on
the SCAN line body (phase is Discovering while exhausted), explaining the board is scanning
because no targets remain. It sits in the body region, so it never occludes the armed-TX
header chips (ADR-0116 clause d) or the CAPTURED/CRACKED banner. Exact coordinates, colour,
and wording are photo-tuned candidates (ADR-0002 §5); the invariant is the warning note
appears iff `huntExhausted`.

**What existing code was considered.** The `targetsExhausted` field joins the existing
`HuntSnapshot` POD beside `discovered`/`rssi`/`hasPmkid` rather than a parallel seam — §4
#18 already routes all cosmetic live-hunt state through this one pull. The hard-filter
predicates were *not* re-expressed; the selection loop's filter block is extracted into the
shared `isSelectable` helper and called from both sites, so the exhaustion count and the
selection decision read identically. The debounce was *not* put in the engine (it has no
cosmetic-timing role and the snapshot is deliberately clockless) and *not* given its own
new source seam (the bool rides the existing snapshot). No new ADR: this implements the
already-recorded ADR-0033 pull-seam and ADR-0116 clause-d header/body discipline; the
`isSelectable` extraction is a refactor, not a new decision.

## Verification

- `test/test_hunt_engine` — Definition-of-Done scenarios 1 and 2: a pool whose every AP is
  open/cracked/submitted reports `huntSnapshot().targetsExhausted == true` after a sweep; a
  pool with an eligible-but-already-attempted AP reports `false` at the end-of-cycle
  re-discovery; selecting a target clears it to `false`; an all-cooled pool reports `true`
  and a pool with one uncooled AP reports `false`. Fail-before/pass-after: the field does
  not exist before this slice.
- `test/test_screen_toast_surface` — Definition-of-Done scenario 3: a fake
  `HuntSnapshotSource` reporting `targetsExhausted = true` raises `ScreenView::huntExhausted`
  only after `kExhaustionDebounceMs` of continuous observation; a sub-window transient does
  not raise it; a return to `false` clears it immediately; the flag is edge-compared so a
  steady exhausted view forces no re-render.
- **Photographic (both renderers), operator-run, deferred (LEDGER)** — the warning note on
  the SCAN line is device draw code eyes-on on the Cardputer/Stick/CYD, like every other HUD
  row (§4 #22/#38/#39). No new verify script: the `scripts/0034-hunt-hud-verify.mjs`
  error-gate half (`[SCREEN] enabled`, no `[FATAL]`) still covers the render path.

## As built

Shipped as designed, host-tested and compiled on both renderer families.

- **Engine (`net/hunt_engine`).** Extracted the selection loop's hard-filter + cooldown block into one
  private `isSelectable(ap, nowMs)` predicate, called from both the selection loop and the exhaustion
  count so the two cannot drift. Added `targetsExhausted_`, set at the `doStartCapturing` fall-through
  only when a re-scan of the frozen pool (ignoring `attemptedThisCycle_`) finds zero selectable APs over a
  non-empty pool, and cleared to `false` on the successful-selection return. `huntSnapshot()` copies it
  into the new `HuntSnapshot::targetsExhausted` POD field (clock-free, cosmetic, read on the app task).
  An adversarial correctness review caught a third writer gap: a sweep that discovers **zero** APs resumes
  straight to Discovering (`Resume::Discovering`) and never reaches `doStartCapturing`, so a prior
  all-filtered cycle's `true` would persist into the empty-pool cycle. Fixed by clearing the flag on the
  `targetCount_ == 0` branch of `tick()` (an empty pool is "nothing in range", not "everything done", and
  exhaustion is scoped to a non-empty pool). Deliberately NOT cleared in `doEnterDiscovering` as the review
  first suggested: that runs on every exhausted re-sweep too, which would reset the surface debounce and
  stop the banner ever appearing. Regression test `test_an_empty_sweep_clears_a_prior_exhaustion`
  (fail-before/pass-after verified).
- **Surface (`surface/screen_toast_surface`).** `render(nowMs)` tracks an `exhaustedSinceMs_` streak
  anchor and raises `ScreenView::huntExhausted` only once the engine has reported exhaustion continuously
  for `kExhaustionDebounceMs` (10 s); a drop back to not-exhausted clears the streak and the flag at once.
  `ScreenView` gained `huntExhausted`, folded into `operator==` for edge-only render.
- **Renderers.** Both `Esp32ScreenRenderer` and `DirectPanelScreenRenderer` draw the SCAN line as
  `"SCAN ch%u  no targets"` in warning amber when `huntExhausted`, in the body region (never over the
  armed-TX header chips, ADR-0116 clause d); normal scanning stays the cyan `"N seen"` line. The
  direct-panel band-change detector gained `huntExhausted` so the state transition repaints the band.
- **Verification.** `test/test_hunt_engine` — `test_snapshot_reports_targets_exhausted_when_all_filtered`
  (DoD 1), `test_normal_end_of_cycle_rediscovery_is_not_exhaustion` (DoD 2), and the review-driven
  `test_an_empty_sweep_clears_a_prior_exhaustion`. `test/test_screen_toast_surface` —
  `test_target_exhaustion_warning_is_debounced_then_clears` and
  `test_a_transient_empty_sweep_restarts_the_debounce` (DoD 3). Full native suite 582/582 green; lint and
  cppcheck green; `m5stick_s3` (sprite) and `cyd_3248s035c` (direct-panel) builds succeed. The warning
  note's colour/wording/position is the photographic half, operator-run, deferred (LEDGER) like every HUD
  photo.
