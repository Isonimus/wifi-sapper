---
id: '0126'
title: "PMF-aware deauth suppression in target selection"
type: architecture
status: accepted
date: 2026-11-27
supersedes: []
superseded_by: []
---

## Context

The endless hunt arms a broadcast deauth/disassoc burst against the AP it is capturing
(ADR-0029 #16), to force a client to reassociate and hand us the 4-way handshake. That
burst is a spoofed, *unprotected* management frame. An AP that mandates Protected Management
Frames (802.11w, RSN IE RSN Capabilities bit 6 `MFPR`) drops any unprotected management
frame claiming a station's address: the client never sees the deauth, never reassociates,
and the capture window elapses with the airtime spent for nothing. PMF is mandatory in WPA3
and increasingly common on modern WPA2, so this is a growing share of targets, not an edge
case. The sibling Adversary repo reached the same conclusion and fixed it
(`adversary:ADR-0153`).

Today the Sapper decodes only the beacon **Privacy bit** (open vs encrypted, ADR-0063 #29)
and never the RSN Capabilities field, so it cannot tell a PMF-Required AP from an ordinary
one and deauths both identically.

The clientless PMKID solicitation path already shipped (ADR-0110 #47) is **unaffected by
PMF**: the open-auth + association-request exchange it drives, and the M1 the AP returns, are
not the robust management class 802.11w protects, so solicitation still reaches a PMF-Required
AP. It is therefore the natural degraded route when deauth is pointless.

Two scope decisions were made by the operator before this was written:

- **Deauth policy on a PMF-Required AP: suppress the deauth, keep targeting.** The AP is
  still tuned to and captured passively, and the PMF-exempt PMKID solicit (if armed) still
  runs; only the wasted deauth frames are withheld. The alternative, skipping the AP
  entirely, was rejected: a PMF-Required AP can still yield a 4-way from an organically
  reassociating client, and a PMKID from solicitation, so skipping it would forfeit real
  captures to save airtime the hunt is spending anyway.
- **Scope: engine-only.** The decoder, the registry field, and the selection change ship
  this slice; a HUD/serial PMF indicator is a deferred follow-up (LEDGER).

## Decision

**Decode the beacon's PMF tier in the pure core, record PMF-Required per discovered AP, and
suppress the armed deauth burst against a PMF-Required target while still capturing and
soliciting it.**

- A pure, host-tested reader `beaconPmf(frame, len) -> {None, Capable, Required}` in
  `net/eapol` walks the RSN IE (id 48) past its two variable-length cipher/AKM suite lists
  to the optional RSN Capabilities field and reads MFPR (bit 6) and MFPC (bit 7). All
  802.11/RSN interpretation stays in the pure core (§4 #8), byte-exact tested like
  `beaconIsOpen`. Anything undecidable (no RSN IE, a minimal RSN IE with no RSN Capabilities
  field, a truncated or malformed element) returns `None`, so the walk **fails toward "not
  required"**: an armed deauth is still attempted and a legitimate deauth is never wrongly
  suppressed.
- `ApRegistry` records `bool pmfRequired` per BSSID off the beacon, through the same §4 #8
  seam as `isOpen`/`rssi`, written in `onFrame` on the driver task and read app-task-side
  only. Only the `Required` tier gates behaviour, so a bool is enough; the `Capable`
  distinction the decoder produces is carried only as far as the pure reader (a future PMF
  HUD badge, deferred, widens the stored field then rather than re-deriving it here).
- `HuntEngine` copies the target's `pmfRequired` at retarget (app task, under the §4 #11
  settle, beside `capturingRssi_`) and `maybeTransmitDeauth` returns early when it is set.
  The suppression is before the cadence check, so **no** deauth frame is built or counted for
  a PMF-Required target; `maybeTransmitSolicit` is untouched, so solicitation still runs. The
  target is still tuned to, captured, and advanced exactly as any other.

The deauth policy is **suppress-not-skip** and PMF-gated: a non-PMF-Required target (PMF-None
or PMF-Capable) deauths exactly as before, so this narrows nothing but the demonstrably
wasted case.

## Consequences

- A standing attack-selection invariant (§4 #53): the hunt never spends an armed deauth on a
  PMF-Required AP, but always keeps targeting it. Added in this commit.
- PMKID solicitation becomes the load-bearing active path on PMF-Required networks. Its
  fail-loud instrumentation (ADR-0110, the `[SOLICIT]` heartbeat) matters more now, since a
  regression there would silently cost the only active reach on that growing class.
- The deauth arm (ADR-0029 #16) and both solicit arms (ADR-0110 #5) are unchanged: this reads
  one more intrinsic beacon property and gates one existing injector on it, adding no new arm,
  seam, or NVS field. A disarmed device is byte-for-byte unchanged (`pmfRequired` is computed
  but only ever consulted inside the already-gated deauth path).
- No new dependency on the precompiled supplicant: `beaconPmf` is a bounded read off the RSN
  IE already in the frame, exactly like `beaconIsOpen`.
- Deliberately **not** done here, deferred to their own ledger items: 802.11v BTM steering as
  a third verb layered on this gate (`adversary:ADR-0153` slices 0155/0156), QoS-Null quiet
  client stimulation (`adversary:ADR-0159`), and a HUD/serial PMF indicator. A future reader
  must not fold the suppression into an all-deauth disarm (it is PMF-gated on purpose), nor
  move the RSN decode into `ApRegistry::onFrame`'s driver context beyond the existing pure
  call (§4 #8/#10).
