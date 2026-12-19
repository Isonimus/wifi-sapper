---
id: '0141'
title: "Event-triggered post-M1 deauth pause to protect the induced four-way"
type: architecture
status: accepted
date: 2026-12-19
supersedes: []
superseded_by: []
---

## Context

`HuntEngine::maybeTransmitDeauth` (src/net/hunt_engine.cpp) fires the armed broadcast
deauth/disassoc burst on a pure time cadence (`deauthIntervalMs`, default 2000 ms) while
Capturing a target, with no regard for what the collector is mid-way through receiving.
The cadence leaves a listen gap between bursts for a client to reassociate and complete a
four-way, but nothing stops a burst landing *inside* the very exchange the deauth induced:
when the AP sends M1 and the burst's next cadence tick falls in the M1 to M2 gap, our
broadcast deauth kicks the client before M2 lands. The client drops, reassociates at a
fresh replay counter, and the exchange we were trying to catch is nullified. The deauth is
meant to be a kick that provokes one reassociation; running it continuously *through* the
handshake it provoked is self-defeating.

ADR-0115 (#49) already protects the *stored* pair from a crossed M1/M2 by validating the
station MAC and replay counter at upload time, so a mispaired capture is never uploaded.
What it does not do is stop the attacker severing the exchange in flight: a correct M1/M2
pair that never completes because our own burst interrupted it is a lost capture, not a
rejected one. This is the sibling's `adversary:ADR-0245` gap, surfaced here in the
0.13.0..0.14.0 capture-path survey and tracked in the LEDGER.

## Decision

Add an event-triggered pause to the armed deauth loop. While Capturing, when an **inbound
M1 or M3** for the target has arrived since the last check, set
`pauseDeauthUntil_ = nowMs + postM1ListenMs`; `maybeTransmitDeauth` returns early (before
the cadence check, so no frame is built or counted) while `nowMs` has not reached that
deadline. The pause composes with, rather than replaces, the burst cadence: it defers a
due burst to let the four-way complete, and `deauthDueMs_` is untouched, so once the pause
elapses the cadence resumes exactly where it was.

### The collector is clockless, so the seam is a counter, not a timestamp

The sibling set `pauseDeauthUntil_` directly inside `processMessage1`/`processMessage3`,
which run on a task with `millis()` in hand. The Sapper cannot do that: the
`HandshakeCollector` is a pure, host-tested accumulator with no clock (ADR-0009), and its
`ingest()` runs in the Wi-Fi driver callback context (§4 #10), which must forward to the
pure core and do nothing else — no clock read, no app-task state. So the collector cannot
stamp a wall-clock pause time.

Instead the collector exposes a **monotonic, clockless counter** (`inFlightMsgSeq()`),
incremented whenever it stores an M1 or an M3 for its target. The engine reads the counter
app-task-side in `maybeTransmitDeauth` (the same place it already reads
`isWpaSecValid()`/`isPmkidValid()`), detects a change against its own `lastInFlightMsgSeq_`,
and converts that edge into the pause deadline using its own app-task clock. All 802.11
interpretation stays in the pure core (§4 #8), the driver callback stays clock-free and
app-task-free (§4 #10), and the collector stays unit-testable without a clock. This is a
deliberate divergence from `adversary:ADR-0245`'s timestamp-in-the-parser mechanism,
forced by the Sapper's purer collector/callback boundary; the observable behaviour (deauth
pauses for a listen window on M1, extended by M3) is identical.

### One counter for M1 and M3

M1 and M3 both set the sibling's pause to the same `now + POST_M1_LISTEN_MS`; M3 "extends"
only in the sense of re-arming from a later instant. So a single counter bumped on either
message, with the engine setting `pauseDeauthUntil_ = nowMs + postM1ListenMs` on any edge,
is behaviourally identical to the sibling's separate M1-sets / M3-extends and is simpler.
M2 and M4 do **not** bump the counter: by M2 the pair we care about is captured (ADR-0115),
and by M4 the exchange is done, exactly the sibling's rationale.

### Exclude our own solicited M1 (the spoofed-STA distinction)

An M1 bumps the counter only when it is **not addressed to our own spoofed solicit STA**
(`defaultSolicitStaMac`, ADR-0110). The clientless-PMKID solicit injector runs in parallel
(§4 #47) and draws M1s *to our spoofed STA*: those are messages we elicited, not a real
client reassociating. Pausing deauth for them is wrong twice over: there is no real
four-way to protect, and with the shipped defaults `solicitIntervalMs == postM1ListenMs`
(both 1500 ms) each solicited M1 would re-arm the pause before it expired, starving the
deauth burst for the entire capture window whenever deauth and solicit are *both* armed (a
supported combination, §4 #47 clause d). So the collector compares the stored M1/M3's
station MAC (read from the whole frame in the pure core, like the ADR-0115 pairing) against
`defaultSolicitStaMac` and skips the bump on a match. M3 never reaches our spoofed STA (we
never send M2, so the AP never sends M3 to it), but the filter is applied uniformly to both
for simplicity. This is the spoofed-STA distinction `adversary:ADR-0245` already names in
its echo-filter note; the first Sapper port dropped it and it is restored here.

### Parameter choices

- **`postM1ListenMs = 1500`**, a `HuntConfig` field (not an exported constant as in the
  sibling). The Sapper keeps its loop tunables in `HuntConfig` (`deauthIntervalMs`,
  `solicitIntervalMs`, ...) so a host test can drive a small value deterministically; this
  one joins them. The value is the sibling's measured as-built: enough slack for a normal
  four-way (M2 within ~50 ms of M1, each step under ~500 ms of 802.11 retry latency in bad
  RF) and well under the default 2000 ms cadence, so a paused burst is deferred, not
  dropped. Architecture-derived against our window cadence; tuning deferred (LEDGER), like
  dwell/settle/deauth-cadence.
- **M1 as the trigger, not M2** — M1 is the earliest "four-way started" signal and the
  M1 to M2 gap is the exact window a stray deauth nullifies; by M2 the client has already
  survived it (the sibling's rationale).
- **Scope: target BSSID only** — the collector's `matchesTarget` already drops any frame
  whose BSSID is not the current target, so a foreign M1/M3 on the parked channel never
  bumps the counter and never idles the attack. No extra scoping is needed (the sibling
  scoped explicitly in `processEAPOL`; here it falls out of the existing filter).

### Scope: the deauth injector only

The pause gates `maybeTransmitDeauth` alone. The solicit (ADR-0110), QoS-Null (ADR-0132),
and BTM (ADR-0134) injectors are untouched: the pause protects an *induced four-way* from
the *deauth* that induced it, and the other three serve different purposes (drawing a
PMKID M1, flushing a buffered rekey, steering a PMF client) that an in-flight M1/M3 does
not contraindicate. This matches the sibling's deauth-only scope.

### Interaction with existing timing

- **PMF suppression (ADR-0126, #53)** — on a PMF-Required target deauth is already
  suppressed outright, so the pause is moot there; the early return for `pauseDeauthUntil_`
  sits beside the PMF early return and neither masks the other.
- **Per-target reset** — `pauseDeauthUntil_` is set to `nowMs` (immediately elapsed, so not
  paused) and `lastInFlightMsgSeq_` to 0 at each retarget in `doStartCapturing`, alongside
  `deauthDueMs_`; `collector_.retarget()` zeroes the counter, so the two start synchronised
  and no stale pause or spurious edge carries across targets. `nowMs` (not 0) is used as the
  "not paused" value so the `reached()` test is wrap-correct for the full millis() range,
  never a 0-sentinel that misreads near the ~24.8-day wrap.
- **Cadence (`deauthDueMs_`)** — unchanged. The pause gates the final decision; it does not
  rewrite the cadence, so operators see the same burst spacing modulo the event-triggered
  gaps.

### Why not alternatives considered

- **Stamp a timestamp in the collector** — forbidden by the clockless-collector /
  clock-free-callback boundary above (§4 #8/#10). Rejected.
- **Pause on M2 instead of M1** — too late; the dangerous window is M1 to M2 (sibling).
- **A vector-per-pair capture store** — the sibling's structural answer to multi-client
  overwrite (our LEDGER M2-write-once item), orthogonal to and larger than this additive
  fix. Rejected here.

## Consequences

- One `uint32_t` counter added to `HandshakeCollector` (`inFlightMsgSeq_`), bumped in
  `ingest()` on an M1/M3 store *unless* the message is addressed to our spoofed solicit STA,
  zeroed by `reset()`/`retarget()`. No heap, no clock, no allocation; the pure collector
  stays host-testable. The collector gains an include of `net/pmkid_solicit.h` for
  `defaultSolicitStaMac()` (the one MAC we spoof).
- Two `uint32_t` added to `HuntEngine` (`pauseDeauthUntil_`, `lastInFlightMsgSeq_`) and one
  `HuntConfig` field (`postM1ListenMs`). The deauth branch grows one edge-detect and one
  early return.
- The engine's app-task read of the driver-task-written counter is the ADR-0033 / §4 #18
  lock-free pattern: the counter is monotonic, a torn read of an aligned `uint32_t` is at
  worst one tick stale, and the `!=` edge test is robust to a missed intermediate increment
  (the next tick catches it). A mistimed pause is a cosmetic-grade degradation (one tick of
  deauth early or late), never a missed capture, so no lock is added to the driver hot path.
- Creates §4 #58: the armed deauth burst is suppressed during a post-M1/M3 listen window.
- No change to the pcap/.22000 output, the PMKID path, PMF handling, or target selection.
  Field smoke test: a deauth-armed target completes a four-way at least as often as before;
  a regression would show the opposite.
