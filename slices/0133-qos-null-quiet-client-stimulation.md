---
id: '0133'
title: "QoS-Null quiet-client stimulation"
type: slice
status: accepted
date: 2026-11-27
supersedes: []
superseded_by: []
---

## Goal

Add QoS-Null Data stimulation as a third capture-window injector (ADR-0132), the intermediate nudge
between passive listening and deauth the Sapper lacked, closing the ledger's QoS-Null item
(adversary:ADR-0159). A QoS Null-Data frame is a data frame, so 802.11w does not drop it: spoofing an
observed client's MAC and toggling the PWR_MGT bit reaches a PMF-Required AP that deauth cannot, and
can flush a buffered GTK rekey or trip an anti-flood teardown into a real four-way. It is armed by its
own independent default-off provisioned toggle beside deauth (ADR-0029) and solicit (ADR-0110), spoofs
one of the target's ADR-0128 observed clients, is not suppressed under PMF-Required (unlike deauth,
ADR-0126), and runs as a non-blocking parallel cadence driver (ADR-0093 #41). It also refines the
ADR-0130 composite score so the client-presence boost and the PMF demote both account for the new lever.

## Definition of Done

- **Given** a hunt with the QoS-Null arm set, a transmitter injected, and a target AP with an observed
  client
- **When** the capture window runs
- **Then** the engine emits QoS-Null frames at the AP spoofing the observed client's MAC, alternating the
  PWR_MGT bit, and the TX-ok counter rises

- **Given** the same hunt but a target AP with **no** observed client
- **When** the capture window runs
- **Then** no QoS-Null frame is emitted for that target (the mechanism needs a real client to impersonate)

- **Given** a target AP that is PMF-Required with an observed client, QoS-Null armed
- **When** the capture window runs
- **Then** QoS-Null is still emitted (it is a data frame, exempt from the ADR-0126 deauth suppression),
  while a co-armed deauth stays suppressed on that target

- **Given** the QoS-Null arm is **not** set (or no transmitter is injected)
- **When** the capture window runs
- **Then** no QoS-Null frame is emitted and the counters stay zero (default-off, operator-armed)

- **Given** `buildQosNullFrame` with a BSSID, a client MAC, a PWR_MGT bit, and a sequence number
- **When** it builds the frame
- **Then** the 26 bytes are the exact QoS Null-Data layout (FC 0xC8, ToDS=1/FromDS=0, PWR_MGT per
  argument, RA=BSSID, TA=client, A3=BSSID, 12-bit sequence, QoS Control 0), and a buffer shorter than 26
  or a null pointer yields 0 with nothing written

- **Given** two equal-signal APs, one with an observed client, with only QoS-Null armed (deauth off)
- **When** target selection scores them
- **Then** the client-bearing AP scores higher (the client-presence boost now fires for the QoS-Null
  lever too), and a PMF-Required AP is not demoted while QoS-Null is armed

## Design

The frame is a pure byte-exact builder `buildQosNullFrame` in the new `net/qos_null` module, host-tested
with each field pinned (`test/test_qos_null`), the read/write-side purity of §4 #8/#15 as for
`deauth`/`pmkid_solicit`. The engine gains a `setQosNullArmed` arm (a third default-off flag beside
`setDeauthArmed`/`setSolicitArmed`), a `maybeTransmitQosNull` injector run in parallel in the Capturing
branch of `tick()`, and `qosNullTxOk/Fail` counters. At retarget it copies one observed client MAC from
the registry (a new `ApRegistry::observedClient(i)` accessor over the ADR-0128 `ApClients::macs` set)
and a `capturingHasClient_` flag; a clientless target makes the injector a no-op. The injector is
non-blocking (a short inline back-to-back mini-burst per due tick, alternating PWR_MGT, then a cadence
gap), mandated by ADR-0093 #41. The composite score (`net/autohunt_scoring`) gains a `qosNullArmed`
input: the client boost fires on `deauthArmed || qosNullArmed`, and the PMF demote is withheld when
`qosNullArmed` (both refinements of ADR-0130 #54 clause (c), tested in `test/test_autohunt_scoring`).
The arm is a provisioned `qosNullStim` toggle (NVS key, no-echo checkbox) through the ADR-0114 #48
`parseSetupFormSubmission` seam, wired in `hunt_loop` so the raw-TX path is injected when any of the
three arms is set.

**Searched / reused:** the `RawTransmitter` seam (deauth/solicit share it), the `reached()` wrap-safe
cadence discipline, the retarget copy pattern (`capturingSsid_`/`capturingRssi_`/`capturingPmfRequired_`),
the ADR-0128 observed-client MAC set (already stored, only a count accessor existed), the
`parseSetupFormSubmission`/`resolveProvisioningUpdate` form seams, and the deauth/solicit serial
heartbeat + verify-script pattern were all reused in place. The pure-builder + engine-injector split
mirrors deauth (ADR-0027/-0029) and solicit (ADR-0110) exactly.

**Not reused (deliberately):** the sibling's blocking 200 ms burst task is not ported (ADR-0093 #41
forbids pausing the loop; the non-blocking inline mini-burst is the substitute, the 10 ms inter-frame
spacing dropped and deferred to tuning). The sibling's fixed per-window stimulation ordering
(deauth, then QoS-Null, then BTM) and its capture-log order field are not ported: the Sapper runs armed
injectors in parallel on independent cadences (ADR-0110 #2), so there is no order to record. A
fabricated locally-administered client MAC (the solicit path's) is deliberately **not** reused as the
QoS-Null source: mechanism (3) needs a real associated client, so a clientless target is a no-op, not a
fabricated-MAC burst.

## Verification

Unit tests on the native lane (the mechanism is pure or host-tested through the fake sniffer/transmitter/
clock), plus an on-air verify for the device-only TX half (§4 #5):

- `test/test_qos_null` pins `buildQosNullFrame`: the exact 26-byte layout against a known vector, the
  PWR_MGT bit set/clear, RA/TA/A3 placement, the 12-bit sequence encoding, and fail-closed on a
  null pointer / an undersized buffer (no partial write).
- `test/test_autohunt_scoring` pins the score refinement: the client boost fires with QoS-Null armed and
  deauth off, the PMF demote is withheld with QoS-Null armed, and the passive/deauth-only cases are
  unchanged.
- `test/test_hunt_engine` covers the injector through the real engine seam: a QoS-Null burst is emitted
  spoofing the observed client when armed; nothing is emitted for a clientless target; QoS-Null is still
  emitted on a PMF-Required target while a co-armed deauth is suppressed; disarmed or transmitter-less =
  no emission and zero counters.
- `test/test_provisioning_store` and `test/test_provisioning_form` cover the `qosNullStim` NVS
  round-trip (absent = false) and the `qosnull` checkbox render/parse.
- `scripts/0134-qos-null-verify.mjs` (`verify:qosnull`, wired in `package.json`) is the on-air half: a
  shipped armed binary logs a repeating `[QOSNULL] txOk=<N>` heartbeat with N>0 and no `[FATAL]`/`[ERROR]`,
  the operator's to run on attached hardware.

## As built

Shipped as designed. `net/qos_null.{h,cpp}` holds the pure 26-byte builder (added to the native
`build_src_filter`); `HuntEngine` gained the `setQosNullArmed` arm, the `maybeTransmitQosNull` parallel
injector with the non-blocking inline mini-burst and the retarget client-MAC copy, and the
`qosNullTxOk/Fail` counters; `ApRegistry::observedClient` exposes the ADR-0128 MAC set; the composite
score folds in the `qosNullArmed` lever; the `qosNullStim` arm is provisioned, rendered, and parsed
through the existing seams and wired in `hunt_loop` with its serial heartbeat. ADR-0132 refines ADR-0130
#54 clause (c) (score) and extends §4 #16/#47's arm model to three flags; the new mechanism is §4 #55.
The native suite is green (`test_qos_null`, the new score and engine cases, the provisioning round-trips);
the three board families link with no `.dram0.bss` overflow. The on-air `verify:qosnull` heartbeat is the
operator's to run (§4 #5). The ledger's QoS-Null item is deleted; QoS-Null constant tuning and
observed-client rotation are added as new ledger items.
