---
id: '0148'
title: "Re-validate and purge unuploadable residue at drain"
type: slice
status: accepted
date: 2026-12-28
supersedes: []
superseded_by: []
---

## Goal

Close the field-unit queue residue the LEDGER tracked after ADR-0146: a hidden-SSID capture (and any
capture stored under an older, looser validity predicate, e.g. a pre-ADR-0115 M1/M2 mispair) that is
already persisted in a device's `CaptureQueue` re-uploads to wpa-sec on every drain forever, because
wpa-sec rejects it, the pwncrack leg calls it terminal-underivable, and the entry is removed only
when *every* backend is terminal (ADR-0109 #46b). Observed on a StickS3: two stuck PMKID captures.

Per ADR-0147, the drain now re-validates each pending capture against the current predicate (via
`parseHandshakePcap`) before any upload and **purges** one uploadable to no backend, rather than
retrying it. This is self-healing (clears residue at the first drain, no reboot), reuses the drain's
existing read + parse, and reuses the one predicate shared by enqueue and the pwncrack hashline, so
the three cannot drift. It closes LEDGER residue (1) and makes the deferred general retry-bound (2)
moot: a blanket "drop after N rejects" is deliberately **not** built, because it would discard a
*valid* capture that wpa-sec rejects transiently (a good capture should keep retrying); ADR-0147
sheds only captures our own validity predicate already rejects.

## Definition of Done

- **Given** a `CaptureQueue` holding one hidden-SSID capture (empty ESSID, enqueued under the old
  predicate via a fake store) and the station associates
- **When** the upload supervisor runs a drain cycle
- **Then** the capture is removed from the queue, no wpa-sec upload is attempted for it, and the
  outcome counts it as `purgedUnuploadable` (not `rejected`), so the cycle goes clean

- **Given** a `CaptureQueue` holding one ordinary wpa-sec-valid capture
- **When** the supervisor runs a drain cycle
- **Then** the capture is uploaded exactly as before (re-validation is transparent to a valid
  capture), and on a terminal accept it is removed and marked submitted

## Design

Add a `size_t purgedUnuploadable` counter to `DrainOutcome` (distinct from `purged`, which is for
unreadable/corrupt bytes). In `UploadSupervisor::drainQueue`, immediately after the pending capture's
bytes are read into `uploadBuffer_` and before the wpa-sec leg, parse the bytes with
`parseHandshakePcap(uploadBuffer_, len, pwncrackHandshake_)`. The reader returns false exactly when
the reconstruction satisfies neither `isWpaSecValid()` nor `isPmkidValid()` (pcap_reader.cpp), i.e.
when the capture is uploadable to no backend. On false: increment `purgedUnuploadable`, `remove()`
the entry (a failed remove is a loud `storeErrors` that keeps the cycle dirty, exactly like the
existing unreadable-bytes purge), and `continue`. On true: fall through to the unchanged legs.

**Existing code considered.** This reuses the drain's existing `uploadBuffer_` read and the
`parseHandshakePcap` seam already imported and used by the pwncrack leg (upload_supervisor.cpp:292),
and the `pwncrackHandshake_` member as the parse target (its "only touched when pwncrack provisioned"
comment is updated: re-validation now parses for every readable capture). No new mount scan, no new
`CaptureQueue` method, no second `CapturedHandshake` member. The up-front purge makes the
`pwncrackUnderivable` branch reachable only for genuine non-hidden edge cases, so its comment is
corrected (it no longer carries the false "wpa-sec still cracks the pcap" rationale ADR-0146
overturned). Deliberately **not** reused: a boot-time `CaptureQueue::pruneInvalid()` (the LEDGER's
original mount-migration wording) — rejected for the self-healing drain-time hook per ADR-0147
(operator confirmed the deviation 2026-12-28).

## Verification

Host-tested in `test/test_upload_supervisor` (no new verify script; the drain is pure policy over the
fake store/uploader, ADR-0004 lane 1). One test covers both Definition-of-Done scenarios in a single
batch, so the valid-capture path proves re-validation is transparent in the same drain the hidden
residue is purged in (no redundant second test):

- `test_stored_hidden_residue_is_purged_at_drain_while_a_valid_capture_still_uploads` — a hidden-SSID
  pcap seeded directly on the fake store (as a pre-fix field unit holds it; the enqueue gate now
  refuses to build one, so `framesToPcapBytes` reproduces the on-flash bytes) is removed on the drain
  with `purgedUnuploadable == 1` and `rejected == 0`, the fake uploader is called exactly once (only
  the valid capture in the batch), both entries leave the queue, and the cycle goes clean. Fail-before
  (purge disabled): the hidden capture is uploaded too (`uploader.calls == 2`) and
  `purgedUnuploadable` stays 0 — confirmed by temporarily short-circuiting the re-validation.

## As built

Shipped as designed. `DrainOutcome` gained `purgedUnuploadable`; `drainQueue` re-validates each read
capture via `parseHandshakePcap` before the legs and purges a parse-failure (ADR-0147). The two
tests above were added and pass (fail-before confirmed on the hidden case). The `pwncrackHandshake_`
comment and the `pwncrackUnderivable` branch comment were corrected. Native suite green; §4 #61
added in the same change. The LEDGER residue item was closed (deleted).
