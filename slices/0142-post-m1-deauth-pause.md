---
id: '0142'
title: "Pause the armed deauth burst during a post-M1/M3 listen window"
type: slice
status: accepted
date: 2026-12-19
supersedes: []
superseded_by: []
---

## Goal

Close the LEDGER bug "armed deauth tramples its own induced 4-way": `maybeTransmitDeauth`
fires on a pure time cadence with no pause after an observed handshake message, so a burst
can kick the client in the M1 to M2 gap and nullify the exchange the deauth itself induced
(ADR-0115 protects the stored pair from a *crossed* M1/M2, but not from an in-flight
exchange being *severed*). Add the event-triggered pause decided in ADR-0141: on an inbound
M1 or M3 for the target, suppress the deauth burst for a short listen window
(`postM1ListenMs`, 1500 ms) so the four-way can complete, composing with the existing burst
cadence rather than replacing it. Ports `adversary:ADR-0245` through the Sapper's clockless
collector seam.

## Definition of Done

- **Given** a deauth-armed engine Capturing a target, after its first burst has fired
- **When** an M1 for that target is ingested and the next cadence tick falls inside
  `postM1ListenMs`
- **Then** no deauth burst is transmitted on that tick (the deauth counters do not grow),
  and once `postM1ListenMs` has elapsed the next cadence-due burst fires again

- **Given** a deauth-armed engine Capturing a target
- **When** a frame identified as M1 or M3 for the target is ingested
- **Then** the collector's `inFlightMsgSeq()` has increased; an M2, an M4, a beacon, a
  non-EAPOL data frame, and any frame for a *different* BSSID leave it unchanged

- **Given** a deauth-armed engine Capturing target A, then advanced to target B
- **When** B's capture window begins
- **Then** no pause carries over from A (a stale M1 seen under A does not suppress B's first
  burst)

## Design

ADR-0141 is the decision; this slice implements it. Two touched modules:

- **`HandshakeCollector`** gains one `uint32_t inFlightMsgSeq_`, bumped in `ingest()` right
  after an M1 (slot 0) or M3 (slot 2) is stored — **unless** that message's station MAC is
  our spoofed solicit STA (`defaultSolicitStaMac`, ADR-0110), which marks an M1 we elicited
  rather than a real client reassociating — and zeroed by `reset()`/`retarget()`. It is
  clockless (ADR-0009): a monotonic counter, not a timestamp, because `ingest()` runs in the
  driver callback (§4 #10) with no clock and the collector is host-tested without one.
  Accessor `inFlightMsgSeq() const`. The solicit-STA exclusion is load-bearing: without it a
  co-armed solicit (cadence == `postM1ListenMs`) would re-arm the pause every burst and
  starve deauth for the whole window.

- **`HuntEngine`** gains `pauseDeauthUntil_` and `lastInFlightMsgSeq_` (both `uint32_t`) and
  a `HuntConfig::postM1ListenMs` field (1500 ms). `maybeTransmitDeauth`, after the
  transmitter/arm guard, reads `collector_.inFlightMsgSeq()`; on a change it records the new
  value and sets `pauseDeauthUntil_ = nowMs + config_.postM1ListenMs`, then returns early
  while `!reached(nowMs, pauseDeauthUntil_)` (before the cadence check, so no frame is built
  or counted). `doStartCapturing` resets `pauseDeauthUntil_ = nowMs` (immediately elapsed,
  wrap-correct, not a 0-sentinel) and `lastInFlightMsgSeq_ = 0` beside the existing
  `deauthDueMs_ = nowMs`, synchronised with `collector_.retarget()` zeroing the counter.

**Existing code considered.** Reused: the pure `reached()` wrap-safe deadline test
(core/deadline.h), the existing `deauthDueMs_` cadence (left untouched — the pause composes
with it), the ADR-0033/§4 #18 lock-free app-task read of driver-task-written collector state
(the counter read mirrors how the HUD snapshot reads the presence flags). Deliberately not
reused: the sibling's timestamp-in-the-parser mechanism (`adversary:ADR-0245`
`processMessage1/3`), rejected because the Sapper's collector is clockless and its callback
is clock-/app-task-free (§4 #8/#10) — the counter seam is the Sapper-correct substitute.
Deliberately not extended to the solicit/QoS-Null/BTM injectors: the pause protects an
induced four-way from the deauth that induced it (ADR-0141 scope).

## Verification

Host unit tests (native lane), each failing before the pause code and passing after:

- `test/test_handshake_collector`: `inFlightMsgSeq()` increments on an ingested M1 and on an
  M3 for the target, and does not move on an M2, an M4, a beacon, a non-EAPOL data frame, a
  frame for a different BSSID, or an M1 addressed to our spoofed solicit STA; `retarget()`/
  `reset()` zero it. (DoD scenario 2.)
- `test/test_hunt_engine`: an inbound M1 suppresses the next cadence-due deauth burst for
  `postM1ListenMs` and the burst resumes after it elapses (DoD scenario 1); an M3 likewise
  arms the pause; a stale M1 under a previous target does not suppress the new target's first
  burst (DoD scenario 3); an M1 the solicit elicited (to our spoofed STA) does NOT pause
  deauth when both arms are set (the adversarial-review regression); PMF suppression and the
  pause early returns coexist.

Behaviour is fully host-assertable (clock-driven state machine over the fake sniffer and
fake clock), so no `scripts/*-verify.mjs` is needed; the on-air deauth heartbeat already has
`scripts/0030-deauth-loop-verify.mjs`, unchanged.

## As built

Shipped as designed. `HandshakeCollector` gained `inFlightMsgSeq_` (bumped on an M1/M3
store, zeroed by `reset()`/`retarget()`) and its accessor; `HuntEngine` gained
`pauseDeauthUntil_`, `lastInFlightMsgSeq_`, and `HuntConfig::postM1ListenMs = 1500`, with
`maybeTransmitDeauth` edge-detecting the counter and returning early inside the listen
window, and `doStartCapturing` resetting both engine fields beside `deauthDueMs_`. All three
Definition-of-Done scenarios are asserted: scenario 1 and 3 in `test/test_hunt_engine`
(M1-suppresses-then-resumes, M3-arms-the-pause, no-carry-across-target, PMF-coexists),
scenario 2 in `test/test_handshake_collector` (the counter moves on M1/M3 only, for the
target only, and zeroes on retarget/reset).

The adversarial review (one Sonnet correctness reviewer, blind to intent) surfaced one
Medium finding and it was fixed at root cause before commit: the counter originally bumped
on *every* M1/M3, so with deauth and solicit both armed the solicit's own elicited M1s (to
our spoofed STA) re-armed the pause every cadence and starved the deauth burst for the whole
window. The collector now excludes an M1/M3 whose station MAC is `defaultSolicitStaMac`
(ADR-0110) — the spoofed-STA distinction `adversary:ADR-0245` already named and the first
port dropped. Two regression tests lock it: a solicit-STA M1 does not bump the counter
(`test/test_handshake_collector`), and with both arms set a solicited M1 does not pause
deauth (`test/test_hunt_engine`), both failing before the exclusion and passing after. §4
#58 added in the same commit as ADR-0141. `npm run lint`, `npm run index`, `npm run
cppcheck`, and the native suite are green.
