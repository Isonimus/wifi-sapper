---
id: '0132'
title: "Quiet-client stimulation via QoS-Null Data"
type: architecture
status: accepted
date: 2026-11-27
supersedes: []
superseded_by: []
---

## Context

The hunt has three capture-time levers today, all armed independently and default-off: the deauth
burst (ADR-0029), the clientless-PMKID solicit pair (ADR-0110), and, orthogonal to both, the PMF-aware
suppression that drops a wasted deauth against a PMF-Required AP while still soliciting it (ADR-0126).
None of them wakes a client that is simply idle or in power-save: deauth needs the client to notice a
management frame (and under PMF-Required 802.11w drops that frame before the client ever sees it), and
solicit impersonates a brand-new station rather than nudging the one already associated.

The sibling repo faced the same gap and added QoS-Null Data stimulation (adversary:ADR-0159). A QoS
Null-Data frame (type 2, subtype 12) is a data frame, so 802.11w does not protect it: the MFP check
that drops a spoofed deauth under PMF-Required does not apply. By spoofing an associated client's MAC
and toggling the 802.11 PWR_MGT bit, an attacker can make the AP buffer then flush whatever it holds
for that client (a queued GTK rekey, for instance), and a sustained stream can trip some drivers'
anti-flood or keep-alive logic into tearing the association down, forcing a real reassociation and a
real four-way. The sibling pins mechanism (3) of the three it documents (sustained client-to-AP
Null-Data with alternating PWR_MGT) as the single attempted behaviour and records honestly that
whether it surfaces EAPOL on any given target is a measurement question, not a guarantee.

Two things make the port to the Sapper non-trivial rather than a transliteration:

1. **The client MAC.** Mechanism (3) spoofs a *real associated* client's MAC; the AP flushes buffered
   frames and runs its anti-flood only for a station it recognises. A fabricated locally-administered
   MAC (what the solicit path uses, ADR-0110) would achieve nothing here: the AP has no buffered frames
   for, and no association with, a MAC it never saw. The sibling has a station scanner feeding it client
   MACs. The Sapper, since ADR-0128, already records each AP's distinct observed-client MACs in
   `ApRegistry` (the observed-client *count* that feeds the composite score, ADR-0130, is a count *of*
   that MAC set). That set is the Sapper's client-MAC source, promoted from a count-only signal to also
   a spoof source.

2. **The blocking burst.** The sibling runs a dedicated attack task and blocks ~200 ms per burst (20
   frames at a 10 ms inter-frame interval). The Sapper's hunt is a single cooperative loop that must
   keep pumping capture, upload, and sync every tick; ADR-0093 (§4 #41) makes "never pause the loop" a
   standing invariant, forbidding exactly that block. The Sapper's existing injectors (deauth, solicit)
   are instead non-blocking cadence drivers reached from `tick()` on the app task.

## Decision

**Add QoS-Null Data stimulation as a third capture-window injector, a parallel cadence driver beside
deauth and solicit, armed by its own independent default-off provisioned toggle, implementing the
sibling's mechanism (3) only. The frame is built byte-exact in a pure module; the client it spoofs is
one of the target AP's ADR-0128 observed clients; it is not suppressed under PMF-Required (that is its
value). It refines the ADR-0130 composite score so the client-presence boost and the PMF demote both
account for the new lever, without superseding ADR-0130.**

Frame construction:

- New pure module `net/qos_null.{h,cpp}` exposes `buildQosNullFrame(uint8_t* out, size_t cap, const
  uint8_t bssid[6], const uint8_t client[6], bool pwrMgt, uint16_t seqNo) -> size_t`, writing the fixed
  26-byte QoS Null-Data frame: frame-control octet 0 = 0xC8 (version 0, type data, subtype QoS-Null),
  octet 1 = ToDS=1, FromDS=0, PWR_MGT per argument; duration 0; Addr1 (RA) = BSSID; Addr2 (TA) = the
  spoofed client MAC; Addr3 (DA) = BSSID; sequence control = (seqNo masked to 12 bits) << 4 (fragment
  0), little-endian; QoS Control = 0x0000 (TID 0); zero payload. Returns 26, or 0 on a null pointer or a
  buffer shorter than 26 (fail loud, never a truncated management-direction frame; quality bar §3). Pure,
  host-testable, no ESP-IDF includes, the read/write-side purity of §4 #8 / #15 as for deauth and
  solicit. A data frame rides the unpatched `esp_wifi_80211_tx` path: no `ieee80211_raw_frame_sanity_check`
  WEAK override is involved, so §4 #52 and the pinned-libs lock are untouched.

The spoofed client:

- At retarget (`doStartCapturing`, app task, under the §4 #11 settle) the engine copies one of the
  target AP's observed-client MACs from `ApRegistry` (a new `observedClient(i)` accessor over the
  ADR-0128 `ApClients::macs` set, same single-producer/single-consumer acquire-load discipline as
  `clientCount`). If the AP has zero observed clients, QoS-Null is a no-op for that target: mechanism (3)
  needs a real associated client, and there is none to impersonate. This is the honest scope of the
  mechanism, not a defect: a clientless AP is the solicit path's job (ADR-0110), and the two run in
  parallel. The registry is not written during Capturing (its onFrame sink is swapped out, ADR-0015), so
  the copied MAC is stable for the window. Only the first observed client is spoofed; rotating across an
  AP's several observed clients is deferred breadth (LEDGER).

The injector:

- `HuntEngine::maybeTransmitQosNull(nowMs)`, called from the Capturing branch of `tick()` alongside the
  existing deauth and solicit injectors (the ADR-0110 #2 parallel model). A no-op unless a transmitter
  is present, the QoS-Null arm is set, and the target had an observed client. It is **not** gated on
  `capturingPmfRequired_`: QoS-Null is unprotected by 802.11w, so suppressing it under PMF-Required
  would discard its one advantage.
- On a due cadence it emits a short inline mini-burst of `qosNullBurstFrames` frames back-to-back (no
  inter-frame sleep), PWR_MGT alternating 1 (buffer) then 0 (flush) so an even burst leaves the AP in
  the flush state rather than stuck buffering, the sequence number incrementing per frame, then re-arms
  the cadence `qosNullIntervalMs` later. Back-to-back rather than the sibling's 10 ms spacing is the
  ADR-0093 #41 non-blocking adaptation: the loop must not block, and a handful of `esp_wifi_80211_tx`
  calls are a sub-millisecond inline cost (the deauth injector already sends two frames per due tick).
  The cadence gap is the sibling's "quiet enough for the sniffer to decode" interval. Whether dropping
  the inter-frame spacing coalesces the PWR_MGT transitions on real hardware is a measurement question
  (tuning deferred, LEDGER); if it does, a per-tick single-frame spacing is the non-blocking fallback.
- Burst-shape defaults (`qosNullBurstFrames` = 10, `qosNullIntervalMs` = 1000) are architecture-derived
  from the sibling's measured values (one burst per second, fewer frames per burst to keep the inline
  cost tiny), not a measurement on the Sapper's window cadence; tuning deferred (LEDGER), like
  dwell/settle/deauth-cadence/solicit-cadence. Monotonic `qosNullTxOk()`/`qosNullTxFail()` counters feed
  a serial heartbeat and the on-air verify, 0 on a disarmed engine.

Composite-score refinement (refines ADR-0130 #54 clause (c); does not supersede it):

- `TargetScoreInputs` gains a `qosNullArmed` flag. The client-presence boost now fires when a client was
  observed AND (deauth OR QoS-Null) is armed: both are client-dependent levers, so an observed client
  makes a QoS-Null-armed hunt more productive exactly as it does a deauth-armed one. The principle of
  clause (c) holds unchanged: still a boost and never a penalty, so a zero-client AP is never
  deprioritised and the clientless-solicit path is never starved.
- The PMF deauth-only demote is additionally withheld when QoS-Null is armed. The demote exists because
  a PMF-Required AP is unproductive when deauth is the *sole* lever (802.11w drops the burst); QoS-Null
  is a PMF-productive lever, so when it is armed a PMF-Required AP is no longer a dead target and must
  not be deprioritised. This mirrors how the demote is already withheld when solicit is armed (the other
  PMF-exempt lever).

Arming (refines §4 #16, extended by ADR-0110 #5):

- A third independent default-off provisioned arm, `qosNullStim` (`ProvisioningRecord`, NVS via §4 #6,
  rendered as a no-echo stored-flag checkbox per §4 #20, parsed by the one `parseSetupFormSubmission`
  seam per ADR-0114 #48). `setQosNullArmed` gates the injector; the shipped raw-TX path is injected when
  any of the three arms is set (`deauthEnabled || pmkidSolicit || qosNullStim`). A non-null transmitter
  still means only "raw-TX available"; three flags now gate what is sent (ADR-0110 #5's two-flag
  refinement extended to three). A device with none armed is byte-for-byte the passive hunt, and a
  device provisioned before this arm existed reads it back false (never silent arming). QoS-Null spoofs
  a real client's MAC, an active-TX behaviour, so it is operator-armed like deauth and solicit (§4 #16);
  the arm label and the what's-new line state that the technique is WIDS-visible, not stealth.

Scope boundaries, pinned so a later reader does not "complete" them silently:

- **Mechanism (3) only.** The AP-to-client wake-up (mechanism 1) and the non-sustained PWR_MGT toggle
  (mechanism 2) are not implemented; their value is lower and their addressing differs enough to be a
  separate builder, not a parameter. A follow-up may add them if evidence shows they help where (3) does
  not.
- **No auto-fallback.** The engine does not auto-select QoS-Null when deauth is suppressed under
  PMF-Required; the operator arms it. Extending the PMF degrade path (ADR-0126) to auto-arm QoS-Null is
  a separate decision this ADR does not make.
- **Parallel cadence, not the sibling's fixed sub-window ordering.** The sibling runs deauth first, then
  QoS-Null, then BTM within a window; the Sapper has no per-window sub-phases, so all armed injectors run
  in parallel on independent cadences (the established ADR-0110 #2 model). The capture log does not record
  a per-window stimulation order (the sibling's log extension is not ported).
- **On-air proof is the operator's.** The builder and the injector policy are host-tested; that an armed
  shipped binary actually puts QoS-Null frames on the air is the device-only half, proven by
  `scripts/0134-qos-null-verify.mjs` run on attached hardware (§4 #5), never in cloud CI.

## Consequences

- One pure builder plus one engine injector plus one registry accessor, matching the deauth and solicit
  patterns. Byte-exact tests on the native lane; the injector policy (cadence, alternation, no-op when
  clientless, not-suppressed-under-PMF) is host-tested through the fake transmitter and clock.
- PMF-Required APs with an observed client gain a lever that 802.11w does not block, where before them
  only the clientless solicit (which impersonates a new station rather than nudging the associated one)
  reached a PMF-Required target. Whether the lever surfaces EAPOL is a measurement question; whether the
  frame reaches the AP at all is answered yes, by the design of the standard.
- The score now ranks a client-bearing AP above an equal-signal beacon-only one whenever any
  client-dependent lever (deauth or QoS-Null) is armed, and stops demoting a PMF-Required AP once a
  PMF-productive lever (solicit or QoS-Null) is armed. A passive or purely-solicit hunt is unchanged.
- An armed device sends roughly `qosNullBurstFrames` frames per `qosNullIntervalMs` per target with an
  observed client during Capturing (about ten per second by default). A WIDS-equipped site logs this; the
  operator picked a PMF-reaching alternative to deauth, not an invisible one.
- No new library or lock dependency: QoS-Null is a data frame on the unpatched TX path, so §4 #52 and the
  pinned-adv-libs snapshot are untouched. Heap cost is one 26-byte stack buffer per TX call; no persistent
  state, in keeping with the in-memory-only discipline of the surrounding hunt state (ADR-0130).
- If field measurement shows mechanism (3) rarely or never surfaces a four-way on real targets, this ADR
  gets a follow-up that pins a different mechanism or retires the arm; the arm label claims stimulation,
  not a deauth replacement.
