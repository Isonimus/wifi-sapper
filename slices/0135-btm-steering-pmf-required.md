---
id: '0135'
title: "802.11v BTM steering injector for PMF-Required targets (opt-in, experimental)"
type: slice
status: accepted
date: 2026-11-27
supersedes: []
superseded_by: []
---

## Goal

Port the last autohunt verb from the sibling (`adversary:ADR-0153`, its slices 0155/0156):
802.11v BSS Transition Management steering, as a fourth capture-window injector on the
shared `RawTransmitter` seam. On a PMF-Required AP where the armed deauth burst is
suppressed (ADR-0126, §4 #53), a spoofed broadcast BTM Request names a bogus candidate
BSSID so a client that honours unprotected BTM against the spec drops its association and
reassociates to the real AP, issuing the four-way we want, without needing the client to be
exchanging data (which QoS-Null's mechanism (3) requires). Armed by its own independent
default-off provisioning toggle (the fourth arm, §4 #16 refined). Whether a spoofed BTM
survives PMF on any real stack is unproven everywhere and the Sapper has not yet put one on
the air, so the feature is honestly experimental: the knob transmits (that is verified by
construction and on-air heartbeat), its downstream effect under PMF is the open question
carried in the LEDGER, not an `(unverified)` UI hedge (`adversary:ADR-0157`). Closes the
"802.11v BTM steering" LEDGER item (adversary:ADR-0153, ADR-0110).

## Definition of Done

- **Given** an armed engine (BTM arm set, transmitter injected) capturing a PMF-Required
  target
- **When** the capture window runs past the BTM initial delay
- **Then** the engine transmits exactly one broadcast BTM Request frame whose source and
  BSSID are the target AP, whose destination is broadcast, whose WNM body has Category=10 /
  Action=7 with the Preferred Candidate List Included and Disassociation Imminent request-mode
  bits set, and whose tag-52 Neighbor Report element carries the candidate BSSID (the target
  BSSID with its locally-administered bit flipped); and no second frame is sent for that lock
  (one-shot, never a burst). Proof: test_hunt_engine (fires-one-after-delay, one-shot).

- **Given** an armed engine capturing a target that is **not** PMF-Required (PMF-Capable or
  open-PMF)
- **When** the capture window runs its full length
- **Then** no BTM Request is transmitted (BTM fires only on PMF-Required, the inverse of
  deauth's suppression: on a non-PMF AP deauth/solicit already work). Proof: test_hunt_engine
  (no-op-on-non-pmf-target).

- **Given** an armed engine capturing a **clientless** PMF-Required target (no observed
  client)
- **When** the capture window runs past the BTM initial delay
- **Then** one BTM Request is still transmitted (BTM is broadcast and client-independent,
  unlike QoS-Null which no-ops clientless). Proof: test_hunt_engine
  (fires-on-clientless-pmf-target).

- **Given** the BTM arm **off** (the default), or no transmitter injected
- **When** autohunt runs any target, PMF-Required or not
- **Then** no BTM Request is ever transmitted and btmTxOk stays 0. Proof: test_hunt_engine
  (disarmed = nothing) + the unarmed-engine assertion.

- **Given** the composite target score with the BTM arm set
- **When** a PMF-Required AP is scored with deauth the only other armed lever
- **Then** the PMF deauth-only demote is withheld (an armed PMF-specific lever means the
  PMF-Required target is not deprioritised), while the client-presence boost is unchanged
  (BTM is client-independent). Proof: test_autohunt_scoring (pmf-demote-withheld-when-btm-armed).

- **Given** a byte-level native test of the pure builder
- **When** `buildBtmRequestFrame` is called with a target BSSID, a candidate BSSID, a
  channel, and a dialog token
- **Then** the returned buffer is the fixed BTM length, starts with a WNM Action management
  header (dest=broadcast, src=BSSID, BSSID=BSSID), carries Category=10 / Action=7 / the echoed
  dialog token / the request-mode bit mask / a little-endian disassoc timer / the validity
  interval, and appends a tag-52 Neighbor Report IE whose body begins with the exact 6-byte
  candidate BSSID followed by the operating class, channel, and PHY type; and it returns 0
  (nothing written) on a null pointer or an undersized buffer. Proof: test_btm.

- **Given** the setup form and the NVS store
- **When** the BTM arm is saved and reloaded
- **Then** `btmSteer` round-trips, defaults off on an absent key, and the `btm` checkbox
  renders its stored state and parses from the submission. Proof: test_provisioning_store +
  test_provisioning_form.

## Design

**What existed and was considered.** The three prior capture-window injectors are the exact
template: the deauth burst (ADR-0029), the solicit two-phase burst (ADR-0110, §4 #47), and
the QoS-Null stimulation burst (ADR-0132, §4 #55). Each is a pure byte-exact builder in
`net/` plus a predicate-gated `maybeTransmit*` in `HuntEngine`, plus a default-off
provisioning arm wired through the §4 #6 NVS seam and the §4 #20 no-echo form, plus a
hunt_loop announce + heartbeat, plus an on-air verify script. BTM reuses this whole shape.

- **Reused:** the shared `RawTransmitter::transmit` seam (the one TX path, §4 #47); the
  `kBroadcastMac` constant from `net/deauth.h` (the destination); the `capturingPmfRequired_`
  datum latched at retarget (ADR-0126); the `reached()` wrap-safe clock; the arm-wiring shape
  across `provisioning_store` / `provisioning_form` / both portals / `hunt_loop`; the
  `withRsnPmf(buildBeacon(...), RsnPmf::Required)` and `buildDataFrame` test helpers.

- **Deliberately not reused:** no deauth/solicit/QoS-Null builder is shared or generalised.
  BTM is a different frame class (a WNM action frame, not a deauth, an auth/assoc, or a
  QoS-Null data frame) with its own 46-byte layout, so a new `net/btm` builder is the right
  duplication over a premature "frame builder" abstraction (quality bar §3, rule of three:
  this is the fourth frame type, each with distinct bytes, and a shared abstraction over four
  unrelated layouts would obscure not clarify). The QoS-Null `observedClient` gate is **not**
  reused: BTM is broadcast and client-independent, so it is gated on PMF only, not on an
  observed client. The sibling's `EffectiveStrategy` resolver is read about but not ported:
  the Sapper has independent arms + the composite score, not a strategy selector.

**Management-frame TX path (the one real divergence from QoS-Null).** A BTM Request is a
robust management action frame, so unlike the QoS-Null *data* frame it rides the *patched*
`esp_wifi_80211_tx` management path (the `ieee80211_raw_frame_sanity_check` WEAK override,
§4 #52) that deauth already uses. No pinned-libs change and no new sanity-check handling:
deauth already proves management TX works through the owned libs, and BTM reuses that exact
path. This is recorded in the builder header and ADR-0134 decision 2.

**Frame layout (46 bytes).** 24-byte management header (FC0=0xD0 mgmt/Action, FC1=0,
duration 0, Addr1=broadcast, Addr2=BSSID, Addr3=BSSID, seq 0), then the WNM body:
Category=10, Action=7, Dialog Token (nonzero, caller-chosen), Request Mode=0x05 (Preferred
Candidate List Included | Disassociation Imminent), Disassoc Timer (2 bytes LE), Validity
Interval (1 byte); then one tag-52 Neighbor Report IE (length 13): candidate BSSID (6) +
BSSID Info (4, 0) + Operating Class (1, the 2.4 GHz class 81) + Channel Number (1, the
target channel) + PHY Type (1). No subelements, so the envelope stays tight and the builder
stays byte-pinnable.

**Injector policy.** `maybeTransmitBtm(nowMs)` in the Capturing branch, after the three
existing injectors: a no-op unless a transmitter is present, the BTM arm is set, and
`capturingPmfRequired_` is true; then, once `btmDueMs_` (set at retarget to
`nowMs + config_.btmInitialDelayMs`) is reached and `btmInjectedThisTarget_` is still false,
build one frame (candidate = target BSSID with byte 0 XOR 0x02), transmit once, latch
`btmInjectedThisTarget_ = true` before counting so a TX failure cannot loop, advance a
nonzero dialog token, and tally `btmTxOk_` / `btmTxFail_` (a build failure counts as a fail,
§3). The latch and the delay are re-anchored at each retarget. One frame per lock, never a
burst.

**Score.** `TargetScoreInputs` gains `btmSteerArmed`; the PMF demote condition gains
`&& !in.btmSteerArmed` so an armed BTM withholds the demote (operator intent to pursue
PMF-Required targets). The client-boost condition is untouched. This refines ADR-0130 #54
clause (c), exactly as ADR-0132 did for QoS-Null, and is pinned by a scoring test.

**Experimental honesty.** The form label is the plain `Enable BTM steering (arm)` with a
`<small>` note that it is experimental and visible to intrusion-detection; the CHANGELOG,
README, and security model carry the PMF-survival caveat; the LEDGER owns the on-air + PMF
proof. No `(unverified)` UI suffix (`adversary:ADR-0157`: the hedge belongs in the ledger,
not the label).

## Verification

- `test/test_btm` (new): byte-exact builder (length, management header incl. broadcast dest,
  WNM Category=10/Action=7, dialog token echoed, request-mode bit mask, little-endian disassoc
  timer, validity interval, tag-52 Neighbor Report body incl. candidate BSSID + operating
  class + channel + PHY type), undersized-buffer refused, null-pointer refused.
- `test/test_autohunt_scoring` (edited): the PMF demote is withheld when the BTM arm is set
  with deauth the sole other lever; a base()-set `btmSteerArmed=false` keeps the existing
  cases unchanged.
- `test/test_hunt_engine` (edited): a BTM arm set on a PMF-Required target fires exactly one
  broadcast BTM Request after the initial delay and never a second for the lock; a non-PMF
  target is a no-op; a clientless PMF-Required target still fires (client-independent); a
  disarmed/transmitter-less engine transmits nothing; a rejected frame counts as a fail.
- `test/test_provisioning_store` + `test/test_provisioning_form` (edited): `btmSteer` NVS
  round-trip + absent-key-off; the `btm` checkbox render + parse.
- `scripts/0136-btm-verify.mjs` (new, wired as `verify:btm` in `package.json`, §3 R11): the
  on-air half (§4 #5, the operator's to run on attached hardware). Gates a repeating
  `[BTM] txOk>0` heartbeat with no `[FATAL]`/`[ERROR]` from a shipped armed binary hunting a
  PMF-Required AP: proof the shipped loop built a BTM Request, the SDK accepted it, and
  `esp_wifi_80211_tx` put it on the air. Whether the frame makes any client roam under PMF is
  the deferred LEDGER question, not what this gate asserts.
- `npm run lint` + `npm run index` + `pio test -e native` + the board builds (no
  `.dram0.bss` overflow: the fourth arm adds a handful of engine members and one 46-byte
  stack buffer).

## As built

Shipped in one commit. The pure builder and the engine injector both landed as designed; the one
real divergence from QoS-Null (the management-frame TX path) is recorded in the builder header and
ADR-0134 decision 2.

- **Pure builder** `src/net/btm.{h,cpp}`: the fixed 46-byte WNM BTM Request (`buildBtmRequestFrame`),
  broadcast DA, BSSID source/A3, Category=10 / Action=7, Request Mode 0x05 (Preferred Candidate List
  Included | Disassociation Imminent), a little-endian Disassociation Timer (200 TU), a Validity
  Interval (0xFF), and one tag-52 Neighbor Report element (candidate BSSID + zero BSSID Info +
  Operating Class 81 + the target channel + PHY Type 7). Fails loud (returns 0, nothing written) on a
  null pointer or an undersized buffer. Wired into the native build (`platformio.ini`).
- **Engine injector** `HuntEngine::maybeTransmitBtm`/`transmitBtmFrame`: a no-op unless a transmitter
  is present, the BTM arm is set, and `capturingPmfRequired_` is true; once `btmDueMs_` (retarget +
  `btmInitialDelayMs`, 4 s) is reached and `btmInjectedThisTarget_` is false, it latches before TX and
  sends exactly one broadcast frame (candidate = target BSSID with byte 0 XOR 0x02), advances a nonzero
  dialog token, and tallies `btmTxOk_`/`btmTxFail_` (a build failure counts as a fail). The latch and
  delay re-anchor at each retarget. App-task only, after the three existing injectors in the Capturing
  branch.
- **Score** `net/autohunt_scoring`: `TargetScoreInputs` gained `btmSteerArmed`; the PMF deauth-only
  demote is withheld when BTM is armed. The client boost is unchanged (BTM is client-independent).
- **Fourth arm**: `ProvisioningRecord.btmSteer` (NVS key `btm_arm`, default off), the `btm` form
  checkbox (render + parse, buffer grown to 6656), both portals' model build, and the `hunt_loop` arm
  wiring (`setBtmArmed`, `[BTM]` announce + 2 s heartbeat). `rawTxArmed` now ORs the fourth arm.

Per-DoD run-through, each met:

1. **PMF-Required target + armed + past the delay → one broadcast BTM, one-shot.** Met.
   `test_btm_fires_once_on_a_pmf_required_target_after_the_delay` asserts no BTM before the delay, one
   after (with the broadcast DA, BSSID source/A3, candidate = LAA-flipped BSSID, Category/Action, and
   the parked channel), and no second frame later in the window.
2. **Non-PMF target → no BTM.** Met. `test_btm_is_a_no_op_on_a_non_pmf_required_target` (PMF-Capable).
3. **Clientless PMF-Required target → one BTM.** Met. `test_btm_fires_on_a_clientless_pmf_required_target`
   (beacon only, no client data frame) proves the client-independence.
4. **Disarmed / no transmitter → nothing.** Met. `test_btm_disarmed_sends_nothing_on_a_pmf_required_target`
   plus the unarmed-engine assertion (`btmTxOk()==0`).
5. **Score: PMF demote withheld when BTM armed; no client boost for BTM.** Met.
   `test_pmf_demote_withheld_when_btm_armed`.
6. **Byte-level builder.** Met. `test_btm` (6 tests): management header, WNM body, little-endian disassoc
   timer, tag-52 Neighbor Report, undersized-buffer refused, null-pointer refused.
7. **NVS + form.** Met. `test_provisioning_store` (round-trip + absent-key-off) and
   `test_provisioning_form` (checkbox render + parse).

Verification evidence:

- `pio test -e native` — 559/559 pass (up 15 from the slice-0133 baseline of 544: 6 `test_btm` + 1
  scoring + 5 engine + 2 store + 1 form).
- `pio run -e m5stickc_plus2` — clean, flash 42.7%, no `.dram0.bss` overflow. `pio run -e cardputer`
  and `pio run -e cyd_3248s035c` — both clean.
- `npm run lint` — 0 errors / 135 docs. `npm run index` — regenerated. `cppcheck` (CI command) — exit 0.
- A blind Sonnet correctness review (diff + CLAUDE.md + INDEX, no intent) found no defect across the
  frame layout, the injector predicate/latch/task-context, the retarget reset, the score totality, the
  NVS/form wiring, and the wrap-safe clock.

On-air verification (`verify:btm`, the operator's to run, §4 #5) and the headline PMF-survival field
test are deferred to the LEDGER: whether a spoofed, unprotected BTM Request actually makes any client
roam under PMF is unproven, so the arm ships honestly experimental (`adversary:ADR-0153`/`-0157`).
