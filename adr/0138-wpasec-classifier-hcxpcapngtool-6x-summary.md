---
id: '0138'
title: "Recognize the hcxpcapngtool 6.x EAPOL-pairs-(total) summary in the wpa-sec classifier"
type: architecture
status: accepted
date: 2026-12-19
supersedes: []
superseded_by: []
---

## Context

The wpa-sec upload-response classifier (`net/wpasec_response`) decides whether wpa-sec accepted a
pcap upload. Its contract (ADR-0017 #2) is: Accepted on a positive count after the
`written to 22000 hash file` label, Duplicate on `already in database` (outranks Accepted), everything
else fail-closed Rejected. ADR-0076 reimplemented that contract as a streaming, O(1)-state classifier
that holds no buffer sized to the response (the no-PSRAM-S3 TLS heap cannot afford one). Both decisions
encoded the then-true fact that wpa-sec echoes hcxpcapngtool's `written to 22000 hash file` summary line,
and the classifier header asserted it outright: "hcx always prints 'EAPOL pairs written to 22000 hash
file...: N'".

That premise is now false. hcxpcapngtool 6.x changed its "summary capture file" wording: the pair count
is reported as `EAPOL pairs (total)......: N` (a fixed prefix padded with a variable run of dots), and the
old `written to 22000 hash file` line is gone. The sibling Adversary measured this on-device against
wpa-sec.stanev.org:443 on 2026-12-16 with hcxpcapngtool 6.3.5, and both appliances upload a pcap to that
same endpoint. Against the upgraded server, the Sapper's classifier matches neither `already in database`
nor `written to 22000 hash file`, so `result()` returns the fail-closed Rejected: every successful upload
is misclassified, `markSubmitted` (ADR-0065 #30) never fires, gate C can never engage, and the hunt
re-targets, re-deauths, and re-uploads the same not-yet-cracked network every cycle.

This is the exact failure mode ADR-0076 was written to kill (`markSubmitted` never fires, gate C dead,
endless re-capture), reached by a different cause: a server-side output-format change rather than a
heap-allocation failure. It is not data loss (wpa-sec still receives the pcap, and the cracked-sync path
that brings recovered keys back is independent of this classification), but it makes the submitted-gate
non-functional and burns airtime and TLS cycles re-uploading handshakes wpa-sec already holds, without
bound for an uncrackable network.

## Decision

Teach the classifier the hcxpcapngtool 6.x summary as a second success/reject signal, keeping the existing
one:

- Add a streaming matcher for the fixed prefix `EAPOL pairs (total)`. On a match, skip the padding run
  (`.`, space, tab, `:`) to the integer N and read it: **N >= 1 -> Accepted**, **N == 0 -> Rejected** (the
  "no valid handshakes" case under the new wording). This mirrors the existing `written to 22000 hash file`
  count semantics, read the same streaming way.
- **Keep** the `written to 22000 hash file` count path and the `already in database` Duplicate path
  (which still outranks). Not every wpa-sec mirror is guaranteed to run hcxpcapngtool 6.x, and the old
  label still appears in the captured test corpus; supporting both formats is cheap and strictly safer than
  swapping one premise for another. Duplicate still outranks a positive count from either format, and the
  verdict stays fail-closed Rejected when nothing matched.
- Implement within ADR-0076's discipline: the new prefix is a second KMP `TokenMatcher` feeding the same
  O(1) count state machine, so no buffer sized to the response is introduced and the no-heap reply path is
  unchanged. `classifyWpaSecResponse(const char*)` stays a thin wrapper over the streaming classifier (one
  implementation, DRY).
- Correct the now-false header premise comment in `wpasec_response.h` to state that the classifier accepts
  either the `written to 22000 hash file` count or the hcxpcapngtool 6.x `EAPOL pairs (total)` count.

This **extends** ADR-0017 #2 (the contract gains a recognized marker) and is implemented under ADR-0076
(the streaming no-heap discipline, unchanged). It supersedes neither: the fail-closed contract and the
no-heap streaming decision both still hold.

## Consequences

- A device talking to an upgraded or a legacy wpa-sec mirror classifies a successful upload as Accepted,
  so `markSubmitted` fires and gate C re-engages: the endless re-upload of already-submitted handshakes
  stops.
- Still fail-closed: an unrecognized body is Rejected and the capture retried, exactly as before.
- No new heap allocation: ADR-0076's no-buffer-sized-to-the-response invariant (§4 #35) is preserved by
  construction, since the new marker is one more streaming matcher.
- §4 #35 is updated to cite this ADR and to name both accepted formats.
- The fix is host-testable at the string level against the new-format body (added to
  `test/test_wpasec_response`): accepted on N >= 1, rejected on N == 0, correct across chunk-boundary
  splits, duplicate still outranking, and the old format still accepted. The field evidence that the new
  format is live is the sibling's 2026-12-16 on-device observation; a Sapper on-air re-confirmation against
  the live server is owed to the operator like the other on-air verifies (LEDGER), but it is not what gates
  the string-level correctness this ADR fixes.
- If wpa-sec ever drops the old `written to 22000 hash file` label entirely across all mirrors, that path
  becomes dead and may be removed then; dual-format support is cheap enough that no deferral is tracked for
  it now.

## Amendment — 2026-12-19: on-air re-confirmation done

The owed Sapper on-air re-confirmation ran tethered on the M5StickC Plus2 (firmware from branch
`fix/adversary-capture-ports`). A real 4-way handshake was captured, queued, drained in an STA window, and
the live `wpa-sec.stanev.org` server's response was classified **Accepted** by the streaming classifier
(`[UPLOAD] wpa-sec result=accepted`), confirming the 6.x format is handled against the current server, not
only host fixtures. Evidence (redacted per ADR-0049): `artifacts/0139-wpasec-hcx6-onair.txt`. The LEDGER
`[audit]` item that tracked this is closed. `markSubmitted`/gate-C fire as an internal consequence of the
Accepted terminal (§4 #30/#35) and are not separately logged in a shipped build; the Accepted verdict is
the observable proof of the fix this ADR made.
