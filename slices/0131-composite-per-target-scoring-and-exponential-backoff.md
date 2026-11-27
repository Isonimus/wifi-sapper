---
id: '0131'
title: "Composite per-target scoring and exponential backoff"
type: slice
status: accepted
date: 2026-11-27
supersedes: []
superseded_by: []
---

## Goal

Replace the hunt's binary RSSI floor (ADR-0068, §4 #31) and fixed miss/cycle backoff (ADR-0070, §4
#32) with a continuous composite per-target score and a per-BSSID exponential cooldown, as decided in
ADR-0130 (which supersedes both). This closes the ledger's composite-scoring item: the Sapper now
orders targets by a score that folds the discovery RSSI, the ADR-0128 observed-client signal, the
ADR-0126 PMF tier, and a prior-failure demote, and retires a repeatedly-empty AP on a widening
cooldown (60 s doubling to a 15 min ceiling) with a guaranteed bounded re-attempt. It also retires
the ledger's ADR-0070 backoff-constant tuning item (those constants are deleted with the mechanism).

The one binding constraint ADR-0128 placed on this consumer is honoured: the client-count term weights
deauth productivity only (a boost when deauth is armed, never a penalty) and so never starves the
clientless PMKID-solicit path (ADR-0110), and a solicited PMKID clears the cooldown exactly as a
four-way does.

## Definition of Done

- **Given** two discovered APs of distinct signal, the stronger discovered second
- **When** target selection runs
- **Then** the stronger AP is attempted first (the score orders by RSSI, superseding the floor's
  discovery-order-within-a-partition rule), and the weaker is still attempted after it (deprioritise,
  never skip)

- **Given** a single discovered AP of weak signal
- **When** target selection runs
- **Then** it is attempted and its handshake captured (no targetable handshake forfeited by a low score)

- **Given** two APs of equal signal, one with an observed client this sweep, with deauth armed
- **When** target selection runs
- **Then** the client AP is attempted first (the client-presence boost), and with deauth disarmed the
  boost is withheld (equal score, discovery order)

- **Given** two APs of equal signal, one PMF-Required, with deauth the only armed lever
- **When** target selection runs
- **Then** the PMF-Required AP is attempted after the non-PMF one (the PMF deauth-only demote), and with
  solicit also armed the demote is withheld (the PMKID solicit is PMF-exempt)

- **Given** an AP that yields an empty capture window
- **When** the window closes and the next cycles run
- **Then** the AP is suppressed until its cooldown expires, a second consecutive miss doubles the
  cooldown, and the AP is always re-attempted once the (widening, capped) cooldown elapses

- **Given** an AP in cooldown with an escalated miss count
- **When** it is re-attempted and captures (a four-way or a clientless PMKID)
- **Then** its memory is cleared: it is attempted immediately next cycle and a fresh miss uses the base
  cooldown, not the escalated span

- **Given** every discovered AP is in cooldown
- **When** target selection runs
- **Then** the hunt falls through to a fresh discovery sweep (never a busy-loop, never a capture)

## Design

The score is a pure free function, `scoreTarget(const TargetScoreInputs&) -> int16_t` in the new
`net/autohunt_scoring` module, host-tested with no radio and each weight pinned by a unit test
(`test/test_autohunt_scoring`). Selection in `HuntEngine::doStartCapturing` changes from the superseded
two-pass floor walk to a single-pass maximum-score scan: among the APs not yet attempted this cycle,
not hard-filtered (open/cracked/submitted/channel-rejected stay orthogonal pre-filters), and not in
cooldown, it picks the maximum-scoring candidate, marks it attempted (the per-sweep
`attemptedThisCycle_` fairness marker), and on a rejected channel picks the next best. The per-BSSID
backoff table (ADR-0070's `BackoffEntry`) becomes `TargetMemory` ({bssid, attempts, nextEligibleMs}),
with the cooldown set on each empty window (`kBaseCooldownMs << min(attempts-1, kCooldownShiftCap)`,
clamped to `kMaxCooldownMs`) and cleared on a capture.

**Searched / reused:** the existing in-engine backoff table, hard-filter chain, capture/empty outcome
hooks (`registerCaptureOutcome`), the `reached()` wrap-safe clock discipline, and the ADR-0128
`ApRegistry::clientCount` signal were all reused in place; the memory table is the evolution of
ADR-0070's, not a rebuild. The pure-score + engine-selection split mirrors the sibling
(`adversary:ADR-0161`) and the repo's own pure-core-plus-thin-consumer pattern (eapol, deauth, pmkid).

**Not reused (deliberately):** the sibling's observed-client *latch* is not ported. The sibling's
`StationScanner` runs only at capture-lock time, so its selection reads a latched prior-window count;
the Sapper's `ApRegistry` accumulates the client count during the discovery sweep itself (ADR-0128), so
the score reads the current-sweep count fresh from the registry at selection with no latch field to
carry. The sibling's WPA2-PSK preference term is not ported either: the Sapper has no auth-mode
discriminator beyond the Privacy bit (open, hard-filtered) and the RSN PMF tier, so there is no
WPA2-vs-WPA3 signal to weight.

The scoring and cooldown constants are architecture-derived defaults carried from the sibling's
measured values, not a measurement on the Sapper's window cadence; tuning is deferred (LEDGER), like
dwell/settle/deauth-cadence. The `kMaxClientsPerAp` cap tuning (ADR-0128) now has a consumer and stays
open (LEDGER).

## Verification

Unit tests, all on the native lane (the whole mechanism is pure or host-tested through the fake
sniffer/clock, so no `scripts/*-verify.mjs` is needed):

- `test/test_autohunt_scoring` pins each weight of `scoreTarget`: the base RSSI offset, the client
  boost (only with deauth armed, withheld under solicit-only, never a penalty), the PMF deauth-only
  demote (withheld when solicit armed or passive), the prior-failure demote accumulate-then-floor, the
  unseen-RSSI sort-lowest case, and additive combination.
- `test/test_hunt_engine` covers the selection and backoff consequences through the real engine seam:
  stronger-before-weaker (RSSI-ordered, superseding the floor), a lone weak AP still captured, strongest
  -first ordering (the inversion of the superseded "no sort"), the client-presence boost flipping order
  (and withheld with deauth off), the PMF demote flipping order (and withheld with solicit armed), the
  cooldown suppress-then-re-eligible, the cooldown doubling per consecutive miss, a capture clearing the
  cooldown and the escalation, a productive hunt never backed off, and all-suppressed degrading to
  re-discovery without a spin.

## As built

Shipped as designed. ADR-0130 supersedes ADR-0068 (its target-ordering half only; the RX-seam rssi
widening is retained, recorded in a dated amendment on ADR-0068) and ADR-0070 (in full). The pure score
lives in `net/autohunt_scoring.{h,cpp}` (added to the native `build_src_filter`); `HuntEngine` selection
is the single-pass max-score scan with the `attemptedThisCycle_` fairness marker, and the `TargetMemory`
table carries the per-BSSID exponential cooldown. §4 rows #31 and #32 are kept and annotated with the
supersession (they are cross-referenced by immutable bodies), and the composite mechanism is the new §4
#54. The native suite is green (`test_autohunt_scoring` 7 cases, `test_hunt_engine` 47). Both the
M5StickC Plus2 and the CYD device links are clean (no `.dram0.bss` overflow: `TargetMemory` replaces
`BackoffEntry` slot-for-slot plus a 64-byte marker array). The LEDGER composite-scoring item and the
ADR-0070 backoff-constant tuning item are both deleted; the `kMaxClientsPerAp` cap tuning item stays.
