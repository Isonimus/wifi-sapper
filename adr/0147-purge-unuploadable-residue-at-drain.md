---
id: '0147'
title: "Purge unuploadable residue at drain instead of retrying it forever"
type: architecture
status: accepted
date: 2026-12-28
supersedes: []
superseded_by: []
---

## Context

ADR-0146 (§4 #60) established that a hidden-SSID (empty beacon ESSID) capture is uncrackable by
every backend and tightened the enqueue gate (`serializeHandshake`, pcap.cpp) so a *new* hidden
capture is never stored. That closes the source, but it does nothing for a capture already persisted
in a field unit's `CaptureQueue` from before the fix. The drain is where that residue does its
damage, and tracing it shows the loop:

`UploadSupervisor::drainQueue` uploads the stored **raw pcap** to wpa-sec (`uploader_.upload`,
upload_supervisor.cpp) without re-deriving or re-validating the handshake. For a hidden capture
wpa-sec answers `Rejected` ("No valid handshakes/PMKIDs found"), so `wpaSecDone` stays false; the
pwncrack leg meanwhile treats the same capture as *terminal-underivable* (no hashline from an empty
ESSID) and returns done. A queue entry is removed only when **every** backend is terminal (ADR-0109
#46b clause (b)), so wpa-sec's standing `Rejected` pins the entry: it is never marked submitted,
never removed, and re-uploads on **every** drain, forever. The inline rationale at
upload_supervisor.cpp (the `pwncrackUnderivable` branch) stated the now-false assumption that
"wpa-sec still has the pcap, which its own ESSID discovery can crack" — the exact premise ADR-0146
overturned. Observed on a StickS3 in the field: two clientless-PMKID captures from a hidden AP
re-submitting on every sync window (diagnosed 2026-12-28 with on-device response-body + pcap dumps).

The same class of residue predates hidden SSIDs: a capture enqueued under an **older** validity
predicate (a presence-only M1/M2 mispair stored before ADR-0115 tightened `isWpaSecValid` to require
a matching station + equal replay) is likewise rejected by wpa-sec every drain and never cleared.
Any future tightening of the validity predicate reopens the same trap.

A boot-time queue migration (the LEDGER's original suggestion) would clear the stuck entries, but
only on the next reboot, at the cost of a separate scan every power-cycle, and acting away from where
the waste occurs. The drain already reads each pending pcap and (for pwncrack) parses it back to a
`CapturedHandshake` via `parseHandshakePcap` (ADR-0109 #46a). Re-validating there is self-healing,
DRY, and acts exactly where the wasted upload would happen.

## Decision

In `drainQueue`, after a pending capture's bytes are read and **before** either backend upload,
re-validate the capture by parsing it with `parseHandshakePcap`. The reader fails exactly when the
reconstruction is uploadable to **no** backend: it gates on `isWpaSecValid() || isPmkidValid()`
(pcap_reader.cpp), the same predicate `serializeHandshake` gates enqueue on and the pwncrack leg
derives its hashline from. A capture that fails re-validation is **purged** (removed from the queue,
counted `purgedUnuploadable`), not uploaded: it is residue, uploadable to neither wpa-sec (the raw
pcap is rejected, since the handshake is not `isWpaSecValid`/`isPmkidValid`) nor pwncrack (no
hashline), now or ever. A capture that re-validates passes through the existing legs unchanged.

The re-validation reuses the drain's existing `uploadBuffer_` (the read target) and
`pwncrackHandshake_` (the parse target), so it adds no heap and no second large member. Because the
purge runs up front, a hidden/unuploadable capture never reaches the pwncrack leg, so the
`pwncrackUnderivable` branch now sees only genuine non-hidden edge cases.

This **reuses one predicate across three sites** (enqueue serialize, drain re-validate, pwncrack
hashline derive) so they cannot drift: tightening `isWpaSecValid`/`isPmkidValid` once (as ADR-0146
did, as ADR-0115 did) now both blocks new residue at enqueue **and** sheds old residue at the next
drain, with no per-predicate migration code.

## Consequences

- The perpetual-re-upload bug is closed for the hidden-SSID trigger and, by construction, for every
  other "stored-but-no-longer-valid" cause (pre-ADR-0115 mispairs included): the LEDGER residue item
  (1) is resolved, and its defense-in-depth retry-bound (2) is moot for any cause the validity
  predicate already rejects. The stuck StickS3 entries clear at its first post-upgrade drain, no
  reboot needed.
- This corrects ADR-0109 #46b's inline assumption that wpa-sec can still crack a hidden pcap; it
  **refines, not supersedes** ADR-0109 clause (b): a capture uploadable to no backend is now terminal
  for every backend *by purge*, which is consistent with "removed only when every backend is
  terminal" rather than an exception to it.
- No good capture is ever false-purged: the re-validation predicate is exactly wpa-sec's acceptance
  condition for this appliance's captures (ADR-0115 made `isWpaSecValid` match wpa-sec's "valid
  handshake"; `isPmkidValid` matches its PMKID extraction), and the Sapper never stores an M2/M3-only
  pcap (its collector requires M1+M2), so there is no wpa-sec-acceptable capture our predicate
  rejects. A structurally broken stored pcap also fails the parse and is purged — the same outcome as
  the existing unreadable-bytes purge, and correct (it was never uploadable).
- Host-tested in `test/test_upload_supervisor`: a stored hidden-SSID capture is purged at drain and
  never uploaded; a valid capture still uploads; the purge counts `purgedUnuploadable` and lets the
  cycle go clean. The device drain is otherwise unchanged (ADR-0017 batched-drain contract intact).
