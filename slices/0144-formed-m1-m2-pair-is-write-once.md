---
id: '0144'
title: "Freeze a formed M1/M2 pair against late-frame clobber"
type: slice
status: accepted
date: 2026-12-19
supersedes: []
superseded_by: []
---

## Goal

Close the LEDGER `[bug]` ported from `adversary` v0.13.3 item (b): a late
mismatched M2 (a second client's, or a different replay counter) overwrites a good
M2 and flips an already-`isWpaSecValid()` capture back to invalid before the app
task drains it, losing the handshake. `HandshakeCollector` keeps only the latest
M1/M2 (ADR-0009), and ADR-0115's pairing check runs at validation time on the app
task while overwrites keep landing on the driver task (§4 #8/#10) — so a pair that
forms and is clobbered inside one tick interval is never observed valid. Implements
ADR-0143: once the stored M1 and M2 form a pair, freeze both slots for the rest of
the capture window. Broadens the sibling's "M2 write-once" to the whole pair,
because the Sapper's clientless-PMKID solicit path (ADR-0110) can clobber the
stored M1 too.

## Definition of Done

- **Given** a collector holding a beacon and a genuine M1/M2 pair (same station,
  equal replay counter) so `isWpaSecValid()` is true
- **When** a later M2 from a different station, or with a different replay counter,
  is ingested for the same BSSID
- **Then** the stored pair is unchanged and `isWpaSecValid()` stays true (the late
  M2 is dropped, not stored)

- **Given** a collector holding a beacon and a genuine M1/M2 pair with the
  clientless-PMKID solicit scenario in play
- **When** a later M1 addressed to our spoofed solicit STA (`defaultSolicitStaMac`)
  is ingested for the same BSSID
- **Then** the stored M1 is unchanged and `isWpaSecValid()` stays true (the
  solicited M1 does not clobber the real one)

- **Given** a collector holding a beacon and a *mispaired* M1/M2 (different
  stations) so `isWpaSecValid()` is false
- **When** the matching M2 (same station and replay as M1) is ingested
- **Then** the slot is overwritten and `isWpaSecValid()` becomes true (the freeze
  engages only on a formed pair, so the open-window accumulation of ADR-0115 is
  preserved)

## Design

The race is driver-task-overwrites versus app-task-reads, so the fix acts at store
time in the pure `HandshakeCollector::ingest()`, not at validation. Before storing
an M1 (slot 0) or M2 (slot 1), if the already-stored M1 and M2 satisfy the existing
`m1m2FormPair()` helper (ADR-0115), drop the new frame. M3/M4 slots are never
frozen. No new member: the lock is derived from the stored pair, and
`reset()`/`retarget()` clear the pair (and thus the lock) as they already do.

**Existing code considered.** Reused `m1m2FormPair()` verbatim (the anonymous-
namespace helper already in `handshake_collector.cpp`), so the freeze predicate and
the validity predicate are one function — no second notion of "is this a pair" to
drift. Reused `defaultSolicitStaMac()`/`stationMac()` only in the test (already
pulled in by ADR-0141). Deliberately did **not** add a `pairLocked_` boolean cache:
it would be derivable from the stored pair (true iff `m1m2FormPair()`), require
reset in two sites, and risk desync, for a per-frame saving of a bounded pointer
read that the callback already affords (ADR-0141 precedent). KISS: the inline
predicate is the simplest thing that holds the invariant. Deliberately did not
broaden to per-client multi-exchange tracking (ADR-0115 / ADR-0143 keep it out of
scope).

## Verification

Host unit tests in `test/test_handshake_collector` (ADR-0004 lane 1), one per
Definition-of-Done scenario, each fail-before/pass-after on the unconditional
overwrite:

- `test_late_mismatched_m2_does_not_clobber_a_formed_pair` — scenario 1.
- `test_solicited_m1_does_not_clobber_a_formed_pair` — scenario 2.
- `test_matching_m2_completes_a_mispair_before_the_freeze_engages` — scenario 3
  (guards against over-freezing: the lock must not engage on a mispair).

No verify script: the behaviour is fully host-assertable on crafted frames (no
radio, filesystem, or timing).

## As built

Shipped exactly as designed. `HandshakeCollector::ingest()` gained one guard before
`store()` for an M1/M2 frame: `if ((slot == 0 || slot == 1) && m1m2FormPair(handshake_)) return;`
placed before the slot is written and before the ADR-0141 `inFlightMsgSeq_` bump, so
a dropped frame neither overwrites the pair nor re-arms the deauth pause. The three
regression tests above were added and registered; all three fail-before
(unconditional overwrite flips the capture invalid / loses the completing M2) and
pass-after. No new struct field or collector member. §4 #59 row added. Verified:
`pio test -e native -f test_handshake_collector` green, full `pio test -e native`
green, `npm run cppcheck`/`npm run lint`/`npm run index` clean.
