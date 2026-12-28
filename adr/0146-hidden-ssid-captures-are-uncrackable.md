---
id: '0146'
title: "Hidden-SSID captures are uncrackable: filter them at validity and target selection"
type: architecture
status: accepted
date: 2026-12-28
supersedes: []
superseded_by: []
---

## Context

A field StickS3 was observed re-uploading the same capture to wpa-sec on every STA drain
window, forever: `[UPLOAD] wpa-sec result=rejected bytes=434` repeating across drains. The
raw TLS response (captured on-device with a throwaway `SAPPER_DIAG_WPASEC_BODY` dump) was
`HTTP 200` + the 55-byte body `No valid handshakes/PMKIDs found in the submitted file.` — a
genuine server rejection the ADR-0076/-0138 classifier reads correctly, not a
classification gap.

A hex-dump of the uploaded pcap (`SAPPER_DIAG_PCAP_DUMP`, parsed offline) showed why: the
capture is of a **hidden (cloaked) AP**. The beacon's SSID element is length 0 (empty
ESSID), and the single EAPOL frame is a clientless-PMKID Message 1 (key-info `0x008a`:
Pairwise + ACK, no MIC) carrying a valid PMKID KDE (`dd14 000fac04 <16-byte PMKID>`). So it
was enqueued through `isPmkidValid` (ADR-0110), not the 4-way `isWpaSecValid` (ADR-0115).

Both cracking backends need the **ESSID** to derive a crackable hash: wpa-sec's
hcxpcapngtool pairs the PMKID (or the 4-way MIC) with the beacon ESSID, and the pwncrack
`WPA*01`/`WPA*02` hashlines take the ESSID as a field (ADR-0108/-0110 already note the
"NUL-SSID limitation" makes *no pwncrack line*). An empty ESSID is therefore uncrackable
*everywhere*. But nothing stopped such a capture being enqueued: the validity predicates
require a beacon, an M1/M2 pair (or a PMKID M1), but **not a non-empty ESSID**. The result
is a capture that can never land a terminal Accepted/Duplicate at wpa-sec and yields no
pwncrack line, so it is never marked submitted (gate C, ADR-0065) and never removed from
the queue (removal needs a terminal verdict or a cracked BSSID, ADR-0059/-0109 #46b): it
re-uploads every drain, wasting the STA window indefinitely.

This is the hidden-SSID analogue of the open-network case (ADR-0063 #29): an open BSS has
*no* handshake to capture; a hidden BSS *has* a handshake but it is uncrackable by this
appliance, which only ever learns an ESSID from the beacon (it parses no probe-response or
(re)association frame, §4 #8/ADR-0009). Either way a capture window or an upload spent on
it is spent for nothing.

## Decision

A **non-empty beacon ESSID is required** for a capture to be valid, and a hidden-SSID AP is
**skipped in hunt target selection**, at two sites:

1. **Capture validity (pure core, `CapturedHandshake`).** Both `isWpaSecValid()` and
   `isPmkidValid()` additionally require `ssid[0] != '\0'`. A capture whose beacon carried
   an empty SSID element is neither wpa-sec-valid nor PMKID-valid, so it is never enqueued
   (the `CaptureReadyObserver` fires only on a terminal, ADR-0031 #17) and never uploaded.
   The ESSID is the one the collector already copies from the beacon (ADR-0009 #3); no new
   frame interpretation is added (§4 #8 holds).

2. **Target selection (`HuntEngine::isSelectable`).** A `DiscoveredAp` that is
   **confirmed-hidden** is hard-filtered out of selection, exactly as an open (ADR-0063),
   cracked (ADR-0061), or submitted (ADR-0065) AP is — never tuned to, captured, or
   deauthed. "Confirmed-hidden" is a distinct `ssidHidden` flag `ApRegistry` records, set
   **only when `beaconSsid` parsed a well-formed zero-length SSID element** — *not* merely
   when the stored `ssid` is empty. This matters because `ApRegistry` is first-sighting-wins
   and immutable (ADR-0068): if a named AP's *first* beacon is malformed/truncated,
   `beaconSsid` returns false and the stored `ssid` is empty though the network is not
   hidden, and every later clean beacon for that BSSID is ignored. Keying the skip on an
   empty `ssid` would then hard-exclude a real crackable AP for the whole discovery cycle.
   So an **undecidable SSID read fails toward capturing** (`ssidHidden` stays false), the
   same direction `beaconIsOpen` (undecidable → not-open → still a target) and `beaconPmf`
   (undecidable → None) take; only a parsed zero-length SSID sets `ssidHidden`. The flag is
   read app-task-side in selection only, never on the `onFrame` path (§4 #8/#10 hold).
   All-confirmed-hidden degrades to re-discovery like all-open/all-cracked (never a spin),
   and the slice-0145 target-exhaustion signal treats a confirmed-hidden-only neighbourhood
   as exhausted (nothing selectable), which is correct: there is nothing the appliance can
   crack. The capture-validity predicates (decision 1) still key on the collector's own
   `ssid`, which is **re-parsed on every beacon over the capture dwell** and only overwritten
   on a successful parse (`HandshakeCollector::ingest`), so a named AP that *is* captured
   always has its ESSID by validation time even if an early beacon was corrupt — the
   first-sighting hazard is unique to the registry, hence the `ssidHidden` flag lives there.

A hidden AP whose SSID this appliance *could* in principle learn later (from a probe
response or an association request a client sends) is **not** pursued: the Sapper parses no
such frame for an ESSID (ADR-0009 #3), so learning it would be new protocol interpretation
in the capture core, out of scope here and deferred (LEDGER).

The empty-ESSID guard is the correctness fix. A separate, optional defense-in-depth bound
on per-capture upload retries (drop/quarantine after N Rejected verdicts) is deferred
(LEDGER): it would cap *any other* future server-reject cause, but the known cause is now
filtered at the source.

## Consequences

- A new §4 standing-invariant row (#60) records the empty-ESSID filter at both the
  validity predicates and target selection, with its host tests.
- **It makes the ADR-0109 #46b "an underivable-hashline capture does not block removal"
  branch unreachable by a valid capture.** An empty beacon ESSID was the only way a capture
  could be enqueued yet yield no pwncrack hashline (ADR-0108/-0110); now such a capture is
  never valid, so every *enqueued* capture has a derivable `WPA*02` (4-way) or `WPA*01`
  (PMKID) line. The defensive `pwncrackUnderivable` counting + non-blocking removal is
  retained (correct and cheap), but its dedicated test could no longer construct the
  scenario and was replaced by `test_a_hidden_capture_reaches_neither_backend`, which
  asserts the hidden capture is rejected at validity before it ever reaches the drain.
- `isWpaSecValid`/`isPmkidValid` gain a one-line ESSID check; the `m1m2FormPair` pairing
  (ADR-0115) and the PMKID extraction (ADR-0110) are unchanged, so no existing valid
  capture regresses except a hidden-SSID one, which was never crackable.
- The hunt no longer spends capture windows (or armed-TX bursts) on a hidden AP, reclaiming
  that airtime like the open-skip does.
- A capture already stuck in a field unit's queue (enqueued before this fix) is not
  retroactively removed by the validity guard — it was enqueued when the old predicate
  accepted it. The deferred bounded-retry net, or a queue migration, would clear such
  residue; until then it drains out only if its BSSID is later cracked or submitted. (The
  observed unit's two stuck captures are hidden-SSID PMKID M1s that will persist until one
  of those paths clears them; a reflash that clears LittleFS also clears them.)
- Hidden-SSID networks are a deliberate capture-coverage forfeit for this appliance,
  documented honestly (README/security-model note) rather than silently dropped.
