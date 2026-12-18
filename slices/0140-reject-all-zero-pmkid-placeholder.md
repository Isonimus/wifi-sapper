---
id: '0140'
title: "Reject an all-zero PMKID KDE placeholder in extractPmkidFromEapol"
type: slice
status: accepted
date: 2026-12-19
supersedes: []
superseded_by: []
---

## Goal

Close the LEDGER `[bug]` that an all-zero PMKID placeholder becomes an uncrackable hash. Some APs advertise
a well-formed PMKID KDE in M1 whose 16-byte value is all zeros, a placeholder rather than a real PMKID. The
pure `extractPmkidFromEapol` (ADR-0110) currently copies those 16 bytes and returns true, so
`buildPmkidHc22000Line` emits a syntactically valid WPA*01 `.hc22000` line that is uploaded to pwncrack and
can never be cracked, and `isPmkidValid`/the live `hasPmkid` predicate treat the capture as a usable PMKID.
Reject an all-zero PMKID at extraction time so a placeholder is treated as "no PMKID" at every call site.
Refines ADR-0110; ports the sibling Adversary's v0.13.3 `pmkid_utils` all-zero guard.

## Definition of Done

- **Given** an M1 whose Key Data carries a well-formed PMKID KDE (tag 0xDD, OUI 00-0F-AC, type 0x04, len >=
  20) whose 16-byte PMKID value is all zeros
- **When** `extractPmkidFromEapol` runs
- **Then** it returns false (no PMKID), so `buildPmkidHc22000Line` emits no line and the PMKID terminal /
  live `hasPmkid` predicates report false

- **Given** an M1 carrying a PMKID KDE with a non-zero value (a single non-zero byte anywhere suffices)
- **When** `extractPmkidFromEapol` runs
- **Then** it returns true and copies the 16-byte PMKID unchanged

## Design

The extractor already locates the PMKID KDE by walking the Key Data element list and `memcpy`s the 16-byte
value into `out`. Add a single guard immediately after the copy: scan the 16 bytes and return true on the
first non-zero byte, else return false. Searched for an existing zero-buffer helper in `net/`; there is none
and introducing one for a single 16-byte scan would be speculative (rule of three), so the scan is inlined at
the one site with a comment citing ADR-0110 and the reason. No call site changes: all three consumers
(`buildPmkidHc22000Line`, the collector's `hasPmkid`, and the engine's live predicate) already treat a false
return as "no PMKID", which is the correct outcome for a placeholder, so a capture with only an all-zero
placeholder is no longer PMKID-terminal and the window keeps hunting for a real handshake.

## Verification

- `test/test_pmkid_utils` (host, wired in the native suite): a new case pins the all-zero KDE -> false
  (fails before this change, which returned true), and a near-all-zero KDE with a single non-zero byte ->
  true, guarding the boundary. The existing non-zero extraction cases continue to pass unchanged.

## As built

Shipped as designed. `extractPmkidFromEapol` gained the post-copy all-zero scan (return true on the first
non-zero byte, else false); the three call sites were unchanged because each already treats false as "no
PMKID". `test/test_pmkid_utils` gained `test_rejects_all_zero_pmkid` (all-zero -> false) and
`test_accepts_pmkid_with_single_nonzero_byte` (boundary -> true); the all-zero case fails before the guard
and passes after. §4 #47's verified_by notes the all-zero guard.
