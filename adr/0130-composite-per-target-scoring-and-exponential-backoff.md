---
id: '0130'
title: "Composite per-target scoring and exponential backoff, superseding the binary RSSI floor and the fixed-cadence backoff"
type: architecture
status: accepted
date: 2026-11-27
supersedes: ['0068', '0070']
superseded_by: []
---

## Context

Two target-selection mechanisms shipped on the single `field-2026-10-01` run and have governed
the hunt since.

ADR-0068 (§4 #31) orders targets by a **binary RSSI floor**: a two-pass walk over the
discovery enumeration attempts every AP at or above `kRssiFloor` (-80 dBm) before any below it,
discovery order preserved within each partition, no RSSI sort. ADR-0070 (§4 #32) retires a
**never-capturing** AP on a **fixed miss/cycle cadence**: `kBackoffMissThreshold` (3) consecutive
empty windows suppress it for `kBackoffCadenceCycles` (5) enumeration cycles, then one retry.

Both are coarse by design, and both deferred their refinement to a later measurement. Three forces
now make that refinement worth taking.

First, the floor is **two buckets where the signal is continuous**. A -50 dBm AP and a -79 dBm AP
sit in the same first-attempted partition and are tried in discovery order, although the stronger is
the better bet; a -81 dBm AP is deprioritised wholesale behind a client-less -70 dBm one that will
never yield. The floor captured the gross effect (capture rate tracks signal) but throws away the
ordering *within* a partition, which is exactly where a continuous score pays.

Second, the fixed backoff is **rigid in both directions**. Three misses is a cliff: a target that
was briefly idle for three windows is suppressed for five whole cycles, and a target that is
genuinely dead is retried on the same five-cycle cadence as one that failed once. A cooldown that
*grows* with demonstrated unproductivity spends fewer windows on the hopeless cases while re-trying a
briefly-idle one sooner.

Third, and the unlock: the hunt now records a **per-BSSID observed-client count** (ADR-0128, §4,
slice-0129). The one signal that most predicts a four-way capture under armed deauth is whether any
station is actually associated, and until slice-0129 nothing carried it into selection. The sibling
autohunt (`adversary:ADR-0161`) already replaced its own floor-equivalent and tombstone-backoff with
a composite per-target score (RSSI plus client-presence plus prior-failure) and an exponential
cooldown, both pure and host-tested. This ADR ports that shape to the Sapper, adapted to the
Sapper's seams and to the binding constraint ADR-0128 placed on this consumer.

ADR-0068 did **two** things: it widened the `FrameConsumer`/`RadioSniffer` RX seam to forward the
receiver's `rssi` datum (§4 #8), and it decided the floor ordering (#31). This ADR supersedes only
the **ordering** decision. The seam-widening is retained and depended upon: the composite score reads
the very same discovery-time RSSI the widened seam delivers. ADR-0068 carries a dated amendment
recording that split; §4 #8 stands unchanged as the seam's authority.

## Decision

Replace the binary RSSI floor and the fixed miss/cycle backoff with a **composite per-target score**
that orders selection within each enumeration cycle, and a **per-BSSID exponential cooldown** that
suppresses a repeatedly-empty AP across cycles with a guaranteed bounded re-attempt. Both load-bearing
principles of the superseded mechanisms are preserved, by construction, in the replacement:

- **Deprioritise, never skip** (ADR-0068 decision 4): within one enumeration cycle every eligible AP
  that is not in cooldown is attempted exactly once, regardless of score. The score orders *which goes
  first*, never *whether*. A weak AP is attempted later in the cycle, never dropped.
- **Bounded re-attempt, never permanent forfeit** (ADR-0070): the cooldown is the only skip, it is
  capped at `kMaxCooldownMs` (15 min), and it always expires, so a suppressed AP is always re-tried.

**Pure scoring function.** The formula is a free function in the pure core, `net/autohunt_scoring`
(`scoreTarget(const TargetScoreInputs&) -> int16_t`), host-tested with no radio, each weight pinned by
a unit test. Selection picks the maximum-scoring eligible candidate.

```cpp
struct TargetScoreInputs {
    int8_t  rssi;             // discovery-time RSSI (kRssiUnset sorts lowest).
    bool    clientsObserved;  // >= 1 distinct station seen on this AP this sweep (ADR-0128).
    bool    pmfRequired;      // RSN IE mandates Protected Management Frames (ADR-0126).
    bool    deauthArmed;      // the deauth lever is armed this hunt.
    bool    solicitArmed;     // the clientless-PMKID solicit lever is armed this hunt.
    uint8_t priorFailures;    // consecutive empty windows for this BSSID (0 == fresh).
};
```

Weights, each cited in a test:

- **Base RSSI**: `score = rssi + kRssiBaseOffset` (100). A -40 dBm AP starts at 60, a -90 dBm at 10,
  an unseen `kRssiUnset` entry at -28, so it sorts last without a special case. This is the continuous
  ordering the floor's two buckets discarded.
- **Client-presence boost**: `+kClientPresenceBoost` (15) when `clientsObserved && deauthArmed`. An
  associated station is what a deauth burst needs to force a reassociation and draw a four-way, so the
  boost weights **deauth productivity only**. It is applied **only when deauth is armed**, and it is a
  **boost, never a penalty**: a zero-client AP simply does not receive it. This is the ADR-0128 binding
  constraint honoured exactly: the client term must not starve the clientless PMKID-solicit path
  (ADR-0110), and a solicit-only or passive hunt gets no client term at all, so a beacon-only AP is
  ordered purely on signal and is never deprioritised for lacking a client it does not need.
- **PMF deauth-only demote**: `-kPmfDeauthOnlyDemote` (20) when `pmfRequired && deauthArmed &&
  !solicitArmed`. Under ADR-0126 an unprotected deauth against a PMF-Required AP is dropped by its
  802.11w stack, so when deauth is the *only* armed lever a PMF-Required target is unproductive and
  should not win a round over an equal-signal non-PMF AP. It is a **demote, not a skip** (an
  unambiguously best PMF target is still attempted, and ADR-0126 still suppresses the wasted burst at
  transmit time). The demote is **withheld when solicit is armed**, because the PMKID solicit is a
  data-frame exchange 802.11w does not protect, so a PMF AP is a full-value solicit target.
- **Prior-failure demote**: `-kPerFailureDemote` (5) per `priorFailures`, floored at
  `-kMaxFailureDemote` (20). A four-times-empty AP is ~20 points worse than a fresh one of equal
  signal, deprioritised within the cycle without being suppressed (the cooldown gate does the
  suppression).

The client-presence term reads the registry's **current-sweep** count directly, not a latched
prior-window hint. This is a deliberate divergence from the sibling: the sibling's `StationScanner`
runs only at capture-lock time, so its selection sees only a latched prior count, whereas the
Sapper's `ApRegistry` accumulates the observed-client count from data frames heard **during the
discovery sweep itself** (ADR-0128), so a fresher, already-in-hand count is available at selection
with no latch to carry. The sibling's WPA2-PSK preference term is **not ported**: the Sapper parses
no auth-mode discriminator beyond the Privacy bit (open, already hard-filtered) and the RSN PMF tier,
so there is no WPA2-vs-WPA3 signal to weight.

**Hard filters stay orthogonal.** The open (ADR-0063 #29), already-cracked (ADR-0061 #28), and
already-submitted (ADR-0065 #30) skips remain **hard pre-filters**, consulted before the score and
removing a candidate outright. They are **correctness** skips: an open AP has no four-way, a cracked
or submitted one is done, so there is nothing to capture, and folding them into a soft score could let
a high-RSSI cracked AP win a round. The score orders only the targetable remainder. A channel the
radio rejects is skipped the same way (never capture off-channel).

**Exponential backoff.** When a capture window closes empty, the just-tried BSSID's memory gets
`attempts++` and

```cpp
nextEligibleMs = nowMs + min(kBaseCooldownMs << min(attempts - 1, kCooldownShiftCap), kMaxCooldownMs)
```

with `kBaseCooldownMs` 60 s, `kCooldownShiftCap` 4, `kMaxCooldownMs` 15 min, giving the schedule
60 s, 120 s, 240 s, 480 s, 900 s, 900 s, ... Selection hard-skips a BSSID while `nowMs <
nextEligibleMs`, regardless of score. A **capture clears the memory** (`attempts = 0`, `nextEligibleMs
= 0`), so a dormant target re-enters the pool at full score the instant a client returns. A capture is
**either terminal**: a wpa-sec-valid four-way **or** a clientless PMKID (ADR-0110), so a solicited
PMKID clears the cooldown exactly as a four-way does, which is the ADR-0128 constraint again at the
backoff gate (a client-less AP that yields PMKIDs under armed solicit is productive and is never
backed off).

**In-memory state, no new flash seam.** The per-BSSID memory lives in a bounded in-RAM table on the
`HuntEngine` (`TargetMemory[kMaxTargetMemoryEntries]`, one discovery sweep's worth), the evolution of
ADR-0070's backoff table: `{bssid, attempts, nextEligibleMs}`, written only in the Quiescing-resume
handler and read only in app-task selection, **never on the `onFrame` driver path**, so §4 #8/#10
hold as before. The cooldown is wall-free `millis()` arithmetic read wrap-safely. There is **no
persisted per-BSSID state**: the score and backoff are a within-session memory, like the sibling's,
and the cross-reboot durable floor stays the cracked/submitted manifests (§4 #27/#28/#30), which the
hard filters already consult. A "prior-success" term needs no store: a success removes the AP via the
cracked/submitted filter, so the only persistent signal a score needs is its inverse, the in-memory
prior-failure count. Table overflow evicts the entry with the smallest `nextEligibleMs` (soonest
eligible or already expired first, actively-cooling entries last), fail-toward-attempting: a
mis-eviction only drops a memory, so the AP is re-attempted fresh, never missed.

**Within-cycle fairness.** Selection attempts each eligible AP at most once per enumeration cycle,
tracked by a per-sweep `attemptedThisCycle` marker reset at each discovery snapshot (the registry is
frozen for the cycle, so the marker is indexed by registry position). This is the max-score analogue
of the superseded cursor walk, and it is load-bearing: without it, a just-captured strong AP (memory
cleared, no cooldown) would be the maximum again and be re-selected immediately, re-capturing it in a
tight loop until the manifest gate caught up. When no eligible, uncooled, un-attempted candidate
remains, the hunt re-discovers (a fresh sweep, never a spin), exactly as the all-filtered and
all-backed-off cases already fall through.

## Consequences

- Target ordering is now continuous and visible in one pure function. A -50 dBm AP is tried before a
  -79 dBm one in the same cycle (the floor tried them in arbitrary discovery order), and an AP with an
  observed client is tried before a beacon-only one of equal signal when deauth is armed. Future
  signals (channel utilisation, a priority tag) extend `TargetScoreInputs` without touching the state
  machine.
- A genuinely dead AP is retried on a widening cadence (60 s up to 15 min) instead of a fixed five
  cycles, spending fewer windows on the hopeless cases; a briefly-idle one is retried sooner (60 s)
  than the old three-miss cliff allowed. The exact constants are architecture-derived defaults carried
  from the sibling's measured values, not a measurement on the Sapper's window cadence; tuning is
  deferred (LEDGER), like dwell/settle/deauth-cadence.
- The ADR-0128 client-count signal has a consumer, so the `kMaxClientsPerAp` saturation now matters;
  the one-line cap tuning stays open (LEDGER). The score reads only `clientsObserved` (count > 0), so
  the slice does not yet distinguish a one-client AP from a four-client one; a graded client weight is
  a later refinement once the cap is tuned.
- Selection cost grows from the floor's two-pass O(N) walk with an O(k) backoff scan per candidate to
  a single-pass O(N) max-score scan with an O(k) memory lookup per candidate, N <= 64 APs, k <= 64
  memories: a few thousand comparisons once per capture window. Negligible.
- RAM on the `HuntEngine` is unchanged in order: the `TargetMemory` table replaces the `BackoffEntry`
  table slot-for-slot (one `uint32_t` cooldown where a `uint32_t` cycle horizon stood), plus a
  64-byte `attemptedThisCycle` marker array.
- PMF-Required is now read at *selection* time, not only at *transmit* time. ADR-0126 suppresses the
  wasted burst inside the window; this ADR deprioritises the deauth-only case upstream so a non-PMF
  alternative of equal signal wins the round, and leaves a solicit-armed PMF target at full value. It
  **extends** ADR-0126, superseding nothing of it.
- Both superseded mechanisms' §4 rows (#31, #32) are kept and annotated with this supersession rather
  than removed, because they are cross-referenced by immutable ADR and slice bodies (ADR-0070,
  ADR-0110, ADR-0116, ADR-0128, slices 0071/0112/0127) whose historical references must stay
  resolvable; the new composite mechanism is §4 #54. ADR-0070 is superseded in full; ADR-0068's seam
  decision survives its supersession (the dated amendment on it records the split).
- The slice (slices/0131) carries the Given/When/Then Definition of Done and the pure-score and
  engine-integration tests. The scoring and cooldown constants above are the ones the slice tests pin:
  any later tuning lands in a superseding ADR, not an in-place edit.
