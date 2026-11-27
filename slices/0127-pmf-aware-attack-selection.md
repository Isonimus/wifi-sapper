---
id: '0127'
title: "PMF-aware attack selection: suppress a wasted deauth against a PMF-Required AP"
type: slice
status: accepted
date: 2026-11-27
supersedes: []
superseded_by: []
---

## Goal

Implement ADR-0126: the hunt reads a beacon's Protected-Management-Frames tier and suppresses the armed
broadcast deauth burst (ADR-0029 #16) against a PMF-Required AP, which an 802.11w stack silently drops, while
still targeting the AP for passive capture and the PMF-exempt clientless PMKID solicit (ADR-0110) as the
degraded route. This closes the `[feature] PMF-aware attack selection` ledger item ported from the sibling
(`adversary:ADR-0153`); the sibling's BTM-steering and QoS-Null items stay open, distinct from this. Scope is
**engine-only**: no HUD or serial PMF indicator (a deferred follow-up, LEDGER). Deauth policy is
**suppress-not-skip**: the AP is still captured, only the wasted deauth frames are withheld.

- **`net/eapol` (pure, §4 #8):** add `beaconPmf(frame, len) -> PmfStatus {None, Capable, Required}`, a
  length-driven, bounds-checked walk of the RSN IE (id 48) past its two variable-length cipher/AKM suite
  lists to the optional RSN Capabilities field, reading MFPR (bit 6) and MFPC (bit 7). Undecidable inputs
  (no RSN IE, no RSN Capabilities field, truncated/malformed element) return `None` — fail toward "deauth
  still attempted", never a wrong suppress. Byte-exact host-tested like `beaconIsOpen`.
- **`ApRegistry`:** `DiscoveredAp` gains `bool pmfRequired`, set in the fully-written entry before the
  `count_` release-store (§4 #10) from `beaconPmf(...) == Required`. Only the Required tier gates behaviour,
  so a bool is enough; the Capable distinction stays inside the pure reader (a future HUD badge widens it).
- **`HuntEngine`:** copy `target.pmfRequired` into `capturingPmfRequired_` at retarget (app task, beside
  `capturingRssi_`), and have `maybeTransmitDeauth` return early when it is set — before the cadence check,
  so no deauth frame is built or counted. `maybeTransmitSolicit` is untouched, so solicitation still runs on
  a PMF-Required target. Targeting, capture, and advance are unchanged.
- **Test double:** `test/support/frame_builders.h` gains `withRsnPmf(beacon, RsnPmf, omitCaps)`, which
  appends a minimal CCMP/PSK RSN IE advertising a chosen PMF tier — the exact suite-list layout the walk
  must step over. Existing beacons carry no RSN IE, so every other test's AP records `pmfRequired = false`
  and the pre-ADR-0126 deauth behaviour is unchanged.
- **§4:** add invariant #53 (PMF-Required deauth suppression) in the same commit as the ADR — the #28–#32
  precedent (a row ships with its enforcing test).

## Definition of Done

**Scenario A — the armed deauth is suppressed against a PMF-Required AP, which is still captured.**
- **Given** the engine is deauth-armed (transmitter injected, deauth arm set) and the single discovered AP
  advertises PMF-Required (RSN IE with MFPR set)
- **When** the engine captures that AP and runs capture-window ticks across the deauth cadence
- **Then** the engine transmits **no** deauth or disassoc frame (the TX seam receives nothing, neither
  txOk nor txFail grows) yet still enters Capturing for the AP (it is targeted, not skipped).
- **Proof:** `test/test_hunt_engine` — fails before (the armed engine deauths every target), passes after.
  See `## As built`.

**Scenario B — a non-PMF-Required AP is still deauthed (the suppression is PMF-gated, not a blanket disarm).**
- **Given** the engine is deauth-armed and the discovered AP advertises PMF-Capable only (MFPC set, MFPR
  clear), so an unprotected deauth still lands
- **When** the engine captures that AP and the deauth cadence falls due
- **Then** the engine transmits the deauth + disassoc burst exactly as for any non-PMF target.
- **Proof:** `test/test_hunt_engine` — fails before only if the suppression were mis-gated to all RSN APs;
  guards against a future all-deauth disarm. See `## As built`.

**Scenario C — a PMF-Required AP is still solicited (the degraded route).**
- **Given** the engine is both deauth-armed and solicit-armed and the discovered AP advertises PMF-Required
- **When** the engine captures that AP and runs capture-window ticks across the solicit cadence
- **Then** the engine transmits solicit frames (solicitTxOk grows) while transmitting no deauth
  (deauthTxOk stays 0) — solicitation is PMF-exempt and is the fall-to route the design promises.
- **Proof:** `test/test_hunt_engine` — fails before (a blanket PMF skip would stop soliciting too), passes
  after. See `## As built`.

**Scenario D — `beaconPmf` decodes each tier and fails toward None.**
- **Given** beacons advertising each of {MFPR set, MFPC-only, RSN-caps-present-no-PMF, RSN-caps-absent,
  no-RSN-IE, malformed-RSN-IE}
- **When** `beaconPmf` reads each
- **Then** it returns {Required, Capable, None, None, None, None} respectively — every undecidable input
  resolves to None without reading past the element.
- **Proof:** `test/test_eapol` — fails before (the symbol does not exist), passes after. See `## As built`.

**Scenario E — `ApRegistry` records PMF-Required off the beacon.**
- **Given** a PMF-Required beacon, a PMF-Capable beacon, and a plain encrypted beacon delivered to `onFrame`
- **When** the registry records each
- **Then** only the PMF-Required AP's `pmfRequired` is true.
- **Proof:** `test/test_ap_registry` — fails before (no such field), passes after. See `## As built`.

## Design

The approach reuses the exact pattern three existing always-on beacon-property filters established, so the
reuse-or-duplicate choice is deliberate and visible (stele:ADR-0013):

- **Searched for and reused:** `beaconIsOpen` (ADR-0063 #29) as the template for an intrinsic, pure,
  byte-exact beacon-property reader and its fail-toward-capturing discipline; `findBeaconIe` (the one
  bounds-checked IE walk in `eapol.cpp`) to locate the RSN IE rather than writing a second walk; the
  `DiscoveredAp` field + `onFrame`-set + app-task-read shape `isOpen`/`rssi` already use (§4 #8/#10); the
  `capturingRssi_`-at-retarget mechanism in `doStartCapturing` as the template for carrying one more
  per-target datum to the Capturing phase; the existing `maybeTransmitDeauth` early-return guards.
- **Considered and deliberately NOT reused:** the `++targetIndex_; continue;` skip idiom the
  open/cracked/submitted/backoff filters use in `doStartCapturing` — rejected because the operator's locked
  policy is suppress-not-skip (still capture the AP), so PMF belongs in the deauth-transmit guard, not the
  target-selection skip. A shared "three-way PMF enum on the registry" was rejected for a bool: only the
  Required tier gates behaviour this slice, and global §3 forbids speculative generality (the deferred HUD
  badge widens the field when it lands, not before).
- **Considered and deliberately NOT done:** moving the RSN decode into the driver-task `onFrame` beyond the
  existing pure call (would breach §4 #8/#10); an all-deauth disarm (would forfeit deauth on the many
  non-PMF targets); BTM/QoS-Null verbs and the HUD indicator (separate ledger items / out of scope).

`beaconPmf` uses a `uint32_t` offset cursor so a malformed suite count (up to 0xFFFF, times the 4-octet
suite length) cannot overflow a 16-bit offset and wrap back inside the element — the one genuine over-read
hazard, which the malformed-RSN-IE test guards. No probe is needed: PMF is a spec-defined bit read, not a
measured quantity.

## Verification

Engine-only and fully host-assertable, so no `scripts/*-verify.mjs` is needed (the behaviour is deterministic
over injected frames and a fake clock/transmitter, not rendering/timing/radio):

- `test/test_eapol` — `beaconPmf` tier decode and fail-toward-None (Scenario D):
  `test_beacon_pmf_required_from_mfpr_bit`, `test_beacon_pmf_capable_from_mfpc_only`,
  `test_beacon_pmf_none_when_rsn_caps_present_but_no_pmf_bits`,
  `test_beacon_pmf_none_when_rsn_caps_field_absent`, `test_beacon_pmf_none_without_rsn_ie`,
  `test_beacon_pmf_malformed_rsn_ie_is_none`.
- `test/test_ap_registry` — the recorded flag (Scenario E): `test_records_pmf_required_flag_from_rsn_ie`,
  `test_plain_encrypted_ap_is_not_pmf_required`.
- `test/test_hunt_engine` — the suppression, the PMF-gating, and the degraded route (Scenarios A/B/C):
  `test_deauth_suppressed_on_pmf_required_target_but_still_captured`,
  `test_deauth_still_fires_on_a_non_pmf_required_target`,
  `test_pmf_required_target_still_solicited_the_degraded_route`.

## As built

Shipped as designed. `beaconPmf` landed in `net/eapol` returning `PmfStatus {None, Capable, Required}` from a
`uint32_t`-cursor walk of the RSN IE past its pairwise/AKM suite lists to the RSN Capabilities field, reading
MFPR (0x40) then MFPC (0x80) in the low octet and failing to None on every undecidable input. `ApRegistry`
records `DiscoveredAp::pmfRequired` from `beaconPmf(...) == Required` in the pre-release-store entry fill.
`HuntEngine` copies it into `capturingPmfRequired_` at retarget beside `capturingRssi_`, and
`maybeTransmitDeauth` returns early when it is set, before the cadence check, so no deauth frame is built or
counted; `maybeTransmitSolicit` was not touched. The test double `withRsnPmf` was added to
`frame_builders.h`. All five Definition-of-Done scenarios are met by the named tests (all fail before the
change: the engine deauthed every armed target, and `beaconPmf`/`pmfRequired` did not exist). §4 #53 was
added and the ledger item deleted in this commit. Native suite green (84 cases across the three affected
suites); `npm run lint` and `npm run index` green; the five board families build.
