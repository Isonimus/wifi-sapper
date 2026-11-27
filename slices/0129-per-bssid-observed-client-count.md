---
id: '0129'
title: "Per-BSSID observed-client count: record distinct stations seen per discovered AP"
type: slice
status: accepted
date: 2026-11-27
supersedes: []
superseded_by: []
---

## Goal

Implement ADR-0128: `ApRegistry` records, per discovered AP, the count of distinct station
MACs seen exchanging data frames with it, so a later composite score can tell a
deauth-worth-it AP (clients in sight) from a beacon-only solicit-or-skip candidate. This
closes the `[feature] per-BSSID observed-client count signal` ledger item ported from the
sibling (`adversary:ADR-0161`) and, subsumed by it, the older `[feature] capture: station
scanner — passive client discovery` item (both are the same passive client-discovery signal,
built as one). Scope is **record-only**: the signal is recorded and host-tested, but no
attack-selection behaviour reads it yet — the composite-score ledger item above consumes it,
bound by the ADR-0128 constraint that a zero count must not starve the clientless-solicit
path (ADR-0110). The sibling's BTM-steering and QoS-Null items stay open and distinct.

- **`net/eapol` (pure, §4 #8):** add `isDataFrame(frame, len)` — Frame Control type 2, any
  subtype, mirroring `isBeacon`. Gates counting to the frames that prove a station is
  exchanging traffic, so no management or control frame is miscounted.
- **`ApRegistry`:** `onFrame` keeps its beacon path and adds a data-frame path: read the
  station and BSSID by DS direction (the existing pure `stationMac`/`frameBssid`), skip a
  group-addressed station, and if that BSSID is already discovered fold the station into the
  AP's distinct-client tally. The tally lives in a parallel `ApClients` array (not inside the
  immutable `DiscoveredAp`), producer-only and atomic-published like the AP table one level
  up; it saturates at `kMaxClientsPerAp` (default 4). `clientCount(i)` reads it app-task-side;
  `reset()` zeroes it.
- **Test double:** `test/support/frame_builders.h` gains `buildDataFrame(bssid, station,
  fromAp)` — a minimal (Null-data) 802.11 data frame in either DS direction, the honest
  minimal "a station exchanged data with this AP" case.
- **No `hunt_loop` wiring and no §4 row:** nothing consumes the count yet (ADR-0128), and the
  registry already receives data frames, so the device glue is unchanged.

## Definition of Done

**Scenario A — distinct stations are counted per AP, deduplicated, beacon-only stays zero.**
- **Given** two discovered APs, one that then exchanges data frames with two distinct
  stations (in both DS directions, one station repeated), the other seeing no client traffic
- **When** the registry records the frames
- **Then** the busy AP's `clientCount` is 2 (the repeat not re-counted) and the beacon-only
  AP's is 0.
- **Proof:** `test/test_ap_registry::test_counts_distinct_clients_per_ap` — fails before
  (`clientCount` does not exist / data frames are ignored), passes after.

**Scenario B — a data frame for an undiscovered BSSID is dropped, not attributed.**
- **Given** one discovered AP and a data frame whose BSSID never beaconed
- **When** the registry records it
- **Then** no AP row is created and the discovered AP's count is untouched (0).
- **Proof:** `test/test_ap_registry::test_client_frame_for_undiscovered_ap_is_dropped`.

**Scenario C — a group-addressed station is not counted.**
- **Given** a discovered AP and From-DS data frames whose destination is a broadcast or
  multicast address
- **When** the registry records them
- **Then** the AP's count stays 0 (a group address is not an individual client).
- **Proof:** `test/test_ap_registry::test_group_addressed_station_is_not_counted`.

**Scenario D — the count saturates at the cap and stays distinct.**
- **Given** a discovered AP exchanging data with more distinct stations than
  `kMaxClientsPerAp`
- **When** the registry records them
- **Then** the count is exactly `kMaxClientsPerAp`, not larger.
- **Proof:** `test/test_ap_registry::test_client_count_saturates_at_the_cap`.

**Scenario E — `reset()` clears the client tallies.**
- **Given** an AP with a recorded client, then `reset()`, then the AP re-discovered at the
  same index
- **When** `clientCount` is read
- **Then** it is 0 (a reused index starts fresh).
- **Proof:** `test/test_ap_registry::test_reset_clears_client_counts`.

**Scenario F — `isDataFrame` classifies data frames and only data frames.**
- **Given** a Null-data frame, an EAPOL data frame, a beacon, a control (RTS) frame, and a
  null pointer
- **When** `isDataFrame` reads each
- **Then** it returns true for the two data frames and false for the beacon, the control
  frame, and the null pointer.
- **Proof:** `test/test_eapol::test_is_data_frame`.

**Scenario G — the bounded tally does not overflow any board's static budget.**
- **Given** the added `ApClients clients_[kMaxDiscoveredAps]`
- **When** the no-PSRAM classic-ESP32 envs link
- **Then** `.dram0.bss` does not overflow (the RAM cost is bounded and affordable).
- **Proof:** the `m5stickc_plus2` and `cyd_3248s035c` device builds (an over-budget
  `.dram0.bss` is a hard link failure, §4 #37 precedent).

## Design

The approach reuses the pure readers the capture core already has, so the reuse-or-duplicate
choice is deliberate and visible (stele:ADR-0013):

- **Searched for and reused:** `stationMac` and `frameBssid` (the DS-direction address
  readers used for ADR-0115 M1/M2 pairing) to read a data frame's station and BSSID without a
  second parse; `isBeacon` as the template for the new `isDataFrame` type reader; the
  `indexOf` scan to match a data frame's BSSID to a discovered AP; the AP table's own
  producer-only append-only atomic-published SPSC discipline as the template for the per-AP
  client tally one level down.
- **Considered and deliberately NOT reused:** putting the count inside `DiscoveredAp` —
  rejected because that record is immutable-after-publish (first-sighting-wins, ADR-0013) and
  the count mutates as frames arrive, a different concurrency lifetime; the parallel
  `ApClients` array keeps the two apart and the immutable record literally immutable. A
  three-state or richer per-client record was rejected for a bounded MAC set: only a distinct
  *count* is needed, and global §3 forbids speculative generality (the composite score reads
  the count, not per-client metadata).
- **Considered and deliberately NOT done:** acting on the count (gating deauth/solicit or
  ordering) — that is the composite-score ledger item and would supersede ADR-0068/ADR-0070;
  folding it in here would entangle a recorded signal with an unfinished policy and violate
  the one-logical-change rule. Moving the data-frame read into the driver callback beyond the
  existing pure call (would breach §4 #8/#10). Counting management frames (probe/auth/assoc)
  as client evidence — deferred; the DS-direction station of a management frame differs and
  `stationMac` returns nullptr for it, so the clean, conservative definition is "a station
  that exchanged a data frame".

`kMaxClientsPerAp` is 4: a RAM-bounded architecture-derived default (total tally cost
`64 * 4 * 6` = 1536 bytes), tuning deferred (LEDGER) like dwell/settle/backoff. The count is
a discovery-phase observation and the signal is asymmetric (nonzero implies clients; zero is
weak evidence), both recorded in ADR-0128 as the reason the policy is deferred and
constrained.

## Verification

Record-only and fully host-assertable (deterministic over injected frames), so no
`scripts/*-verify.mjs` is needed:

- `test/test_eapol` — `isDataFrame` (Scenario F): `test_is_data_frame`.
- `test/test_ap_registry` — the recorded count and its edges (Scenarios A-E):
  `test_counts_distinct_clients_per_ap`, `test_client_frame_for_undiscovered_ap_is_dropped`,
  `test_group_addressed_station_is_not_counted`, `test_client_count_saturates_at_the_cap`,
  `test_reset_clears_client_counts`.
- The `m5stickc_plus2` and `cyd_3248s035c` device links (Scenario G) — the bounded tally
  fits the no-PSRAM static budget.

## As built

Shipped as designed. `net/eapol` gained the pure `isDataFrame` (Frame Control type 2, any
subtype). `ApRegistry::onFrame` keeps its beacon-discovery path and adds a data-frame path:
`isDataFrame`-gated, it reads the station (`stationMac`) and BSSID (`frameBssid`) by DS
direction, skips a group-addressed station, and folds a new station into the matching
discovered AP's tally. The tally is a parallel `ApClients clients_[kMaxDiscoveredAps]` (the
identity record `DiscoveredAp` untouched and still immutable-after-publish), producer-only
with a release-stored per-AP `count` a reader loads with acquire, saturating at
`kMaxClientsPerAp` (4); `reset()` zeroes it; `clientCount(i)` exposes it. The test double
`buildDataFrame` was added. No `hunt_loop` wiring and no §4 row (record-only). All seven
Definition-of-Done scenarios are met by the named tests (the client-count and `isDataFrame`
tests fail before the change: neither the symbol nor the field existed). Native suite green
(test_eapol + test_ap_registry 45 cases across the two affected suites); `npm run lint` and
`npm run index` green; the no-PSRAM classic-ESP32 envs link with no `.dram0.bss` overflow.
