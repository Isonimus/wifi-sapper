---
id: '0139'
title: "wpa-sec classifier recognizes the hcxpcapngtool 6.x EAPOL-pairs-(total) summary"
type: slice
status: accepted
date: 2026-12-19
supersedes: []
superseded_by: []
---

## Goal

Close the LEDGER `[bug]` that the wpa-sec upload classifier is stale against the current server. The sibling
Adversary measured (wpa-sec.stanev.org:443, 2026-12-16, hcxpcapngtool 6.3.5) that the server now reports the
pair count as `EAPOL pairs (total)......: N` and no longer prints the `written to 22000 hash file` line the
Sapper's `WpaSecResponseClassifier` anchors Accepted on, so every successful upload falls through to the
fail-closed Rejected, `markSubmitted` never fires, and gate C (§4 #30) is dead: the hunt re-uploads every
not-yet-cracked BSSID forever. Teach the classifier the new format while keeping the old one, under ADR-0138,
within ADR-0076's streaming no-heap discipline.

## Definition of Done

- **Given** a wpa-sec reply body carrying the hcxpcapngtool 6.x line `EAPOL pairs (total)......: 1` and no
  legacy label
- **When** it is classified (whole-string and across every chunk-boundary split)
- **Then** the verdict is Accepted

- **Given** a reply body carrying `EAPOL pairs (total)......: 0` (new-format "no valid handshakes")
- **When** it is classified
- **Then** the verdict is Rejected

- **Given** a reply body that carries both `already in database` and a positive `EAPOL pairs (total)` count,
  in either order
- **When** it is classified
- **Then** Duplicate outranks and the verdict is Duplicate

- **Given** a legacy reply body carrying `written to 22000 hash file...: N` (N >= 1)
- **When** it is classified
- **Then** the verdict is still Accepted (the old format is retained, not swapped)

## Design

The classifier already streams the body through KMP `TokenMatcher`s with O(1) state and no response-sized
buffer (ADR-0076). Searched for the existing count machinery in `net/wpasec_response.{h,cpp}` and reused it:
add a second matcher `pairsTotalMatcher_` for the fixed prefix `EAPOL pairs (total)` that opens the same
`AfterLabel -> ReadingCount` count scan the `written to 22000 hash file` matcher opens, so a count >= 1 from
either label latches `accepted_`. Deliberately did **not** add a separate parser or a buffered re-scan (that
would reintroduce the fault class ADR-0076 removed) and did **not** remove the legacy label path (un-upgraded
mirrors, and the existing fixtures, still emit it). The `EAPOL pairs (total)` prefix pads the label with a
variable dot run, already handled by the `AfterLabel` state that scans to the first digit on the line, so no
new padding logic is needed. Duplicate (`already in database`) keeps its independent every-byte match and its
outranking/terminal semantics unchanged.

## Verification

- `test/test_wpasec_response` (host, wired as part of the native suite): new cases pin the four Definition-of-
  Done scenarios: new-format Accepted on N >= 1, new-format Rejected on N == 0, Duplicate outranking a positive
  new-format count in either feed order, and the legacy `written to 22000 hash file` format still Accepted; each
  new-format case is asserted whole-string and across a per-byte (worst-case) chunk split, matching the
  existing fixture discipline so a verdict cannot depend on how TLS split the bytes.
- On-air re-confirmation against the live wpa-sec server (an Accepted verdict + `markSubmitted` observed) is the
  operator's to run (§4 #5) and is tracked in the LEDGER, not gating this slice: the string-level correctness is
  fully host-asserted, and the field evidence that the new format is live is the sibling's 2026-12-16 on-device
  measurement.

## As built

Shipped as designed. `WpaSecResponseClassifier` gained a second streaming matcher for the `EAPOL pairs (total)`
prefix feeding the shared count state machine; the legacy `written to 22000 hash file` path and the
`already in database` Duplicate (outranking, terminal) path are unchanged, and no response-sized allocation was
introduced (ADR-0076 / §4 #35 preserved). The `wpasec_response.h` premise comment was corrected to state that
either count label is accepted. `test/test_wpasec_response` gained cases for all four Definition-of-Done
scenarios, each whole-string and per-byte-split. All four scenarios pass; each new count case fails before the
matcher was added (the new-format body classified Rejected) and passes after. §4 #35 updated to cite ADR-0138
and name both formats.
