---
id: '0128'
title: "Per-BSSID observed-client count signal"
type: architecture
status: accepted
date: 2026-11-27
supersedes: []
superseded_by: []
---

## Context

The hunt orders targets by a binary RSSI floor (ADR-0068, §4 #31) and retires a
never-capturing AP on a fixed miss/cycle cadence (ADR-0070, §4 #32). Neither reads the one
signal that most directly predicts whether an attack window will pay off: **is anyone
connected to this AP.** A deauth burst (ADR-0029, §4 #16) only produces a 4-way handshake
if a client is associated to be knocked off and reassociate; against a genuinely
client-less AP it is spent airtime, and the clientless PMKID solicit (ADR-0110, §4 #47) is
the better verb there. Today the Sapper cannot tell the two apart: `ApRegistry` records
only each discovered AP's beacon-derived identity, channel, open/PMF flags, and
discovery-time RSSI (§4 #8).

The sibling Adversary added a per-target composite score (RSSI + observed-client count +
prior-success) and an exponential backoff built on it (`adversary:ADR-0161`). Porting that
scoring to the Sapper is a separate, larger change that would likely supersede ADR-0068 and
ADR-0070; it **depends on** an observed-client-count input that does not exist here yet.
This ADR records that input, on its own, as a prerequisite.

The signal is cheaply available: the promiscuous sniffer already admits **data** frames (it
must, to capture EAPOL), and the pure core already reads a data frame's station and BSSID by
DS direction (`stationMac`/`frameBssid`, used for the ADR-0115 M1/M2 pairing). So counting
distinct stations per AP needs no new seam and no new radio behaviour, only that
`ApRegistry` stop ignoring the data frames it already receives.

The signal is **asymmetric**, which shapes how a consumer may use it. A nonzero count is
strong evidence a client is present (we saw its traffic). A **zero** count is weak evidence
of absence: a real client whose data frame simply was not sniffed during a brief
channel dwell also reads zero. This asymmetry is the reason the behavioural policy is
deferred and constrained (below), not shipped here.

## Decision

**`ApRegistry` records, per discovered AP, the count of distinct station MACs seen
exchanging data frames with it. This slice records the signal only; no attack-selection
behaviour reads it yet.**

- **Counted from data frames, in the pure core.** `onFrame` keeps its beacon-discovery path
  unchanged and adds a data-frame path: a new pure `isDataFrame` (Frame Control type 2, any
  subtype, mirroring `isBeacon`) gates it, then the existing `stationMac` and `frameBssid`
  read the station and BSSID by DS direction. All 802.11 interpretation stays in the pure,
  host-tested core (§4 #8); the driver callback still only forwards raw bytes (§4 #10). A
  group-addressed station (the I/G bit, a multicast/broadcast destination on a From-DS
  frame) is not an individual client and is skipped. A data frame whose BSSID is not yet
  discovered is dropped, not attributed: the count belongs to an AP we have a beacon for.

- **A distinct, bounded, saturating count.** Each AP's stations are deduplicated against a
  bounded per-AP table (`kMaxClientsPerAp`, default 4, an architecture-derived RAM-bounded
  default like the dwell/backoff constants, tuning deferred — LEDGER). Past the cap the
  count saturates rather than growing: "at least this many clients" is signal enough for the
  deauth-worth-it vs beacon-only distinction, and the figure stays a true *distinct* count
  (a station that cannot be deduplicated is not counted).

- **The tally is the one mutable-after-publish datum, quarantined and SPSC-safe.** An AP's
  identity (`DiscoveredAp`) stays immutable once published — first-sighting-wins, never
  rewritten (ADR-0013). The client count, by contrast, keeps growing as frames arrive, a
  different concurrency lifetime, so it lives in a **parallel `ApClients` array** indexed
  alongside the AP table, not inside `DiscoveredAp`. It keeps the same single-producer/
  single-consumer discipline one level down: only `onFrame` (driver task) writes, appending a
  never-before-seen MAC and then release-storing the per-AP `count`; a reader (app task)
  loads `count` with acquire and reads only the MACs below it, each fully written before the
  count that publishes it. `reset()` zeroes the tallies before republishing an empty table,
  so a reused AP index starts fresh. The count is read app-task-side only, in future target
  selection, never on the `onFrame` path (§4 #8/#10 hold, as for every other registry field).

- **Record-only; the behavioural policy is deferred and constrained.** No code gates
  deauth, solicit, or ordering on the count in this slice, so no `hunt_loop` wiring changes
  (the registry already receives the frames). The composite-score slice
  (`adversary:ADR-0161`, LEDGER) is where a consumer reads it, and it is **bound by the
  asymmetry above**: the count may *raise* an AP's deauth priority when nonzero, but a zero
  count must **not** starve the clientless PMKID-solicit path (ADR-0110) — a solicit reaches
  a client-less or not-yet-observed AP that deauth cannot, so withholding it on weak evidence
  of "no clients" would forfeit real captures. That constraint is recorded here and enforced
  by the slice that acts on the signal.

## Consequences

- `ApRegistry` gains a per-AP observed-client count (`clientCount(i)`), `net/eapol` gains
  `isDataFrame`, and `onFrame` now processes data frames in addition to beacons. A disarmed
  or discovery-only device is otherwise unchanged; the count is computed but, until the
  composite-score slice, read by nothing but its tests.
- **No new §4 standing invariant yet.** This records a signal with no behavioural consumer,
  so there is no attack-selection definition-of-done rule to assert. The standing invariant
  that weights selection by the count — and that honours the no-starve-solicit constraint —
  is created by the composite-score slice that consumes it. This slice is an application of
  the existing §4 #8/#10 purity boundary, not a new rule.
- The count is a **discovery-phase** observation: `ApRegistry` consumes frames only while the
  engine is discovering (the capture phase routes frames to the collector), so the count
  reflects stations seen during discovery sweeps since the last `reset()`, not a continuous
  census. That is sufficient for the coarse deauth-vs-solicit distinction it exists to feed,
  and the asymmetry constraint already accounts for its incompleteness.
- A future reader must not move the client count into `DiscoveredAp` (it would break that
  record's immutable-after-publish contract), nor fold the deauth-vs-solicit policy into this
  recording step, nor let a zero count suppress solicitation (the constraint above). The
  RAM cost (`kMaxDiscoveredAps * kMaxClientsPerAp * 6` bytes) is bounded by construction; a
  board-link budget check is part of the slice's verification.
