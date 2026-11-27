---
id: '0134'
title: "802.11v BTM steering as a fourth capture-window injector for PMF-Required targets"
type: architecture
status: accepted
date: 2026-11-27
supersedes: []
superseded_by: []
---

## Context

ADR-0126 (§4 #53) made the hunt PMF-aware: against a PMF-Required AP the armed deauth
burst is suppressed, because 802.11w drops the unprotected spoofed deauth and the burst
only spends airtime. The degraded route there is the PMF-exempt levers: the clientless
PMKID solicit (ADR-0110, §4 #47, a data-frame EAP exchange 802.11w does not protect) and
QoS-Null quiet-client stimulation (ADR-0132, §4 #55, a data frame 802.11w does not
protect). A PMF-Required AP is therefore targeted and captured passively, solicited, and
QoS-Null'd, but it is never deauthed.

The sibling (`adversary:ADR-0153`) layered one more verb on that same PMF gate: 802.11v BSS
Transition Management steering. A spoofed BTM Request names a bogus candidate BSSID the AP
appears to be steering its clients toward; a client that honours it drops its current
association reaching for a BSS that is not there, and in reassociating to the real AP it
issues the four-way we want. The sibling shipped it in two slices (`adversary:slice-0155`
Auto Hunt, `adversary:slice-0156` Clientless) and later dropped the `(unverified)` UI
suffix in `adversary:ADR-0157`, moving the honest open question to its ledger once the knob
and the TX were lab-confirmed. BTM is the last autohunt verb from the sibling the Sapper has
not yet ported.

The value gap it fills: on a PMF-Required AP the Sapper operator has passive capture,
solicit, and QoS-Null. BTM adds an 802.11v nudge that, if a client honours unprotected BTM
against the spec, forces a roam and a reassociation four-way without needing the client to
already be exchanging data (which QoS-Null's mechanism (3) requires).

Two port non-trivialities shaped this decision:

- **A BTM Request is a robust management action frame, not a data frame.** QoS-Null (§4
  #55) is a data frame, so it rides the unpatched `esp_wifi_80211_tx` path and touches
  neither the `ieee80211_raw_frame_sanity_check` WEAK override nor the pinned-libs lock.
  BTM is the opposite: a WNM action frame (management class), so it rides the *same patched
  management-TX path deauth uses* (the WEAK override of §4 #52, ADR-0124). This is a reuse,
  not a new seam: the deauth path already proves management-frame TX works through the owned
  libs, so BTM needs no libs change and no new sanity-check handling.

- **The sibling split with-client and clientless into two slices; the Sapper unifies
  them.** The sibling's Auto Hunt BTM fired on PMF-Required targets and its Clientless BTM
  fired regardless of PMF. Both built the identical frame from the identical predicate; the
  split was an artefact of the sibling's two capture *modes*. The Sapper has one hunt loop
  and no mode selector, and a BTM Request is *broadcast* (destination `FF:FF:FF:FF:FF:FF`),
  so it needs no known client MAC: one injector reaches every associated client (the
  with-client roam) and aims to surface a quiet one (the clientless nudge) at once. There is
  nothing to split.

The honesty question is unchanged from the sibling and unresolved everywhere: whether a
spoofed, unprotected BTM Request survives PMF on any real client stack is unproven. On
paper 802.11w protects robust management frames, so a spoofed BTM should fail exactly as a
spoofed deauth does under MFPR; in practice some stacks have been reported to honour it
against the spec. The Sapper has not yet put one on the air at all. `adversary:ADR-0157`
settled where that hedge belongs: not in the UI label (which conflates "does the knob
transmit a BTM" with "does that frame make any client roam under PMF"), but in the ledger.

## Decision

**Ship 802.11v BTM steering as a fourth capture-window injector, armed by its own
independent default-off provisioned toggle, firing one broadcast BTM Request per
PMF-Required target per lock.** Six load-bearing points:

1. **Pure byte-exact builder.** `buildBtmRequestFrame` lives in the pure `net/btm` module
   (header + impl), host-unit-tested on the native lane with no radio, the write-side
   purity of §4 #8/#15 as for `buildDeauthFrame` / `buildAuthRequest` / `buildQosNullFrame`.
   It lays out the fixed 46-byte frame: a 24-byte management header (FC type=mgmt
   subtype=Action, Addr1=broadcast, Addr2=Addr3=target BSSID), the WNM BSS Transition
   Management Request body (Category=10, Action=7, a nonzero Dialog Token, a Request Mode
   byte with Preferred Candidate List Included (bit 0) and Disassociation Imminent (bit 2)
   set, a little-endian Disassociation Timer, a Validity Interval), and one tag-52 Neighbor
   Report element whose body is the candidate BSSID (6) + BSSID Info (4) + Operating Class
   (1) + Channel Number (1) + PHY Type (1), no subelements. It fails loud (returns 0,
   nothing written) on a null pointer or a too-small buffer, never a truncated frame
   (quality bar §3), as every builder does.

2. **Management-frame TX path, not the data path.** A BTM Request is a robust management
   action frame, so it is transmitted through the shared `RawTransmitter` seam over the
   *patched* management-TX path (the `ieee80211_raw_frame_sanity_check` WEAK override, §4
   #52), exactly as deauth is. It does **not** ride QoS-Null's unpatched data path. So, by
   contrast with §4 #55 clause (b), the BTM arm does depend on the pinned-libs weak-symbol
   property deauth already depends on; it adds no new dependency on top of that.

3. **Fourth independent default-off arm.** A new `ProvisioningRecord.btmSteer` (NVS-backed
   via the §4 #6 seam, no-echo stored-flag checkbox §4 #20), default **false**, independent
   of `deauthEnabled` / `pmkidSolicit` / `qosNullStim`. This **refines §4 #16 to four
   flags**: the raw-TX path still ships in every binary, and a device with none of the four
   arms set is byte-for-byte the passive hunt. Armed only by an explicit check, since BTM
   impersonates an AP steering its clients (an active-TX behaviour), like the other three
   arms. A device provisioned before this arm existed reads it back false (never silent
   arming).

4. **Fires only on PMF-Required targets, broadcast, one-shot after a delay.** The engine
   injector `maybeTransmitBtm` runs in the Capturing branch (app task, reached from
   `tick()`, never on the `onFrame` driver path, so §4 #8/#10 hold). It fires only when a
   transmitter is present, the BTM arm is set, and the target is PMF-Required
   (`capturingPmfRequired_`, the ADR-0126 datum). This is the **inverse of deauth's
   suppression**: deauth is suppressed on PMF-Required and fires elsewhere (§4 #53); BTM
   fires *only* on PMF-Required, because on a non-PMF AP the deauth or solicit paths already
   work and BTM adds nothing (the sibling's non-PMF skip). It is **not** gated on an observed
   client (unlike QoS-Null, §4 #55 clause d): the frame is broadcast, so it reaches every
   associated client and aims to surface a quiet one. It is **one-shot per target lock**: a
   single frame per capture window, fired once an initial delay has elapsed
   (`btmInitialDelayMs`, the half-window analogue of the sibling's "first half" / "10 s"
   rule, so passive capture and solicit get a head start), never a burst (the sibling's firm
   rule, kept because BTM is WIDS-visible and its effect under PMF is unproven). The latch is
   cleared and the delay re-anchored at each retarget. The candidate BSSID is the target
   BSSID with its locally-administered bit flipped (byte 0 XOR 0x02): a plausible decoy MAC
   distinct from the real AP, with no decoy BSS stood up behind it (karma-style multi-BSS
   backing is out of scope, deferred).

5. **Score refinement (ADR-0130 #54 clause (c)).** `TargetScoreInputs` gains a
   `btmSteerArmed` field, and the PMF deauth-only demote is **additionally withheld when the
   BTM arm is set**: the demote exists to deprioritise a PMF-Required AP where deauth is the
   sole armed lever (its burst is dropped), but BTM is a PMF-Required-*specific* lever, so an
   operator who arms it has declared intent to pursue PMF-Required targets, and demoting
   those targets contradicts that intent. The justification is weaker than solicit's or
   QoS-Null's (those definitely reach a PMF-Required AP; BTM only *might*, pending the
   survival question), so it rests on operator intent rather than proven reach, and the
   demote is only a soft ordering nudge (passive capture runs regardless). The **client
   boost is unchanged**: BTM is client-independent (broadcast, with a clientless nudge
   story), so it does not weight the client-presence term the way deauth and QoS-Null do.

6. **Experimental honesty in the ledger, not the UI (adversary:ADR-0157).** The arm's UI
   label is the plain `Enable BTM steering (arm)`, not an `(unverified)` hedge: the knob
   does what its name says (it transmits a BTM Request), and the open question is whether
   that frame makes any client roam under PMF. That question (and the fact the Sapper has
   not yet put a BTM on the air at all) is carried loudly in the CHANGELOG, the README, the
   security model, and a tracked LEDGER item (the on-air heartbeat proof, the PMF-survival
   client-stack matrix, and the two outcomes: confirmed-on-any-stack records the matrix;
   rejected-everywhere renames the arm to legacy non-PMF-only or reverts it).

Scope boundaries (deliberately not ported or deferred):

- **Only the broadcast one-shot.** No decoy AP backs the candidate BSSID (multi-BSS /
  karma is a separate deferral), and no re-inject cadence (one frame per lock, not a
  periodic stream).
- **No effective-strategy resolver.** The sibling's `EffectiveStrategy` (Deauth / PMKID /
  Both, degraded by PMF) is not ported: the Sapper expresses attack intent through its four
  independent arms and the ADR-0130 composite score, not a strategy selector, so BTM is a
  parallel injector alongside deauth/solicit/QoS-Null, never a fifth strategy value.
- **No CSA.** Channel Switch Announcement injection (the sibling's sibling verb) shares the
  PMF gate but is its own frame and its own future decision.
- **HUD armed-TX chip and on-air proof deferred.** The persistent armed-TX HUD chip for the
  BTM arm folds into the existing QoS-Null/armed-TX HUD ledger item; the on-air TX heartbeat
  and the PMF-survival proof are the operator's to run (§4 #5), tracked in the LEDGER.

## Consequences

- A fourth default-off operator-armed active-TX lever. The §4 #16 invariant becomes four
  flags; the passive-by-default, shipped-in-every-binary posture is unchanged (a device with
  none of the four arms is byte-for-byte the passive hunt, and a pre-upgrade device reads the
  new arm back false).
- The BTM arm shares the patched management-TX path with deauth, so it inherits deauth's
  dependency on the pinned-libs weak-symbol property (§4 #52) and adds no new one. A reader
  must not assume BTM rides QoS-Null's unpatched data path: it is a management frame.
- ADR-0130 #54 clause (c) gains a BTM term (the PMF demote is withheld when BTM is armed);
  the client boost is untouched. The score stays a pure, host-tested function.
- The on-air and PMF-survival questions are open and honestly carried in the ledger, not
  claimed in the UI. If a field pass shows BTM is rejected under PMF on every stack tested,
  the arm becomes legacy non-PMF-only or is reverted in a follow-up ADR; if honoured on any
  stack, a follow-up records the client-stack matrix and the label stands.
- §4 gains row #56 (the BTM-steering invariant), added in the same commit as this ADR.
