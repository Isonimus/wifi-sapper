---
id: '0143'
title: "A formed M1/M2 pair is write-once for the rest of the capture window"
type: architecture
status: accepted
date: 2026-12-19
supersedes: []
superseded_by: []
---

## Context

`HandshakeCollector` keeps only the **latest** M1 and the **latest** M2 for its
target BSSID (ADR-0009): each `ingest()` of an M1/M2 overwrites the slot
unconditionally. ADR-0115 (#49) made `isWpaSecValid()` require that the stored M1
and M2 form a pair (same station, equal replay counter), so a mispaired capture is
never uploaded. But that check runs at **validation time on the app task**, while
frames keep arriving and overwriting slots on the **driver task** (§4 #8/#10). The
two tasks are the hazard.

Within one app-task tick interval a capture can form a genuine pair and then lose
it before the app task ever looks:

1. M1 (client X, rc=7) arrives, stored.
2. M2 (client X, rc=7) arrives, stored. The capture is now `isWpaSecValid()` — a
   crackable four-way is in hand.
3. A **later frame overwrites a slot and breaks the pair** before the next tick:
   - a second client's M2 (client Y), or a different-replay M2, clobbers slot 1; or
   - with the clientless-PMKID solicit armed (ADR-0110 #47), a solicited M1
     addressed to our spoofed STA clobbers slot 0.
4. The app task ticks, reads `isWpaSecValid()` → **false**, and the good capture is
   gone. The window keeps hunting as if nothing had been caught.

No bad upload results (ADR-0115 still rejects the mispair at the gate); the cost is
a **lost good capture** on a busy or solicit-armed target. This ports the sibling
`adversary` v0.13.3 item (b), which framed it as "M2 write-once." On the Sapper the
solicit path can clobber the stored **M1** too, so the fix is the pair, not M2
alone (see Decision).

## Decision

**Once the stored M1 and M2 form a wpa-sec-valid pair, both slots are frozen for
the rest of the capture window.** In `ingest()`, before storing an M1 (slot 0) or
an M2 (slot 1), if the already-stored M1 and M2 satisfy `m1m2FormPair()`
(ADR-0115), the new frame is dropped. M3 and M4 are never frozen (they are not the
upload gate, and a later one is harmless). The freeze is derived from the stored
pair itself, so it needs no new member: `reset()`/`retarget()` already clear the
stored frames, which clears the lock with them.

**Freeze the pair, not just M2.** The sibling repo locked M2 only, because in the
common deauth-forced case the M1 comes from a stable AP and only M2 varies across
clients. The Sapper additionally runs clientless-PMKID solicitation (ADR-0110),
which elicits M1s the AP addresses to our spoofed STA (`defaultSolicitStaMac`);
after a real client's pair is captured, one such solicited M1 would overwrite the
real M1 and break the pair — the same failure class as a late M2, on the other
half. Locking only M2 would leave that hole open, so the invariant is the formed
pair.

**The check belongs at store time, in the pure core, not at validation time.** The
race is driver-task-overwrites-versus-app-task-reads, so protecting the pair
requires acting where the overwrite happens — in `ingest()`. ADR-0115 deliberately
kept the pairing read off the callback path for cost; protecting a formed pair
requires it there, and the cost is negligible and bounded: a few `memcmp`s and two
8-byte counter reads per M1/M2 frame, allocation-free and non-blocking, the same
class of read ADR-0141 already added to `ingest()` for the solicit-STA exclusion.
All 802.11/EAPOL interpretation stays in the pure, host-tested core (§4 #8), and
the callback still allocates nothing and does not block (§4 #10). No capture struct
grows.

**The first genuine pair wins and sticks.** The lock engages only once a *valid*
pair exists, so the ADR-0115 open-window cases are untouched: a mispair (solicited
M1 vs ambient M2, or an M1 retransmit with an incremented replay counter beside an
old-counter M2) is **not** a pair, so slots stay writable and the window keeps
accumulating until the matching half arrives and completes the pair. Only after a
real pair forms does the collector stop overwriting it.

## Consequences

- A capture that reaches a valid M1/M2 pair cannot be flipped back to invalid by a
  later frame, so a busy AP or a solicit-armed hunt stops silently discarding good
  captures. A truer success count, not a regression.
- The pure core now reads the stored pair (station MAC + replay counter) in
  `ingest()` for an M1/M2 frame, where before ADR-0115 read it only at validation.
  Bounded, allocation-free, off nothing that blocks; §4 #8/#10 hold.
- A *better* later capture of the same pair (e.g. one that would also carry M3/M4
  from the same exchange) is not adopted once a valid M1/M2 is held. This is
  deliberate: the held pair is already crackable, and M3/M4 land in their own
  unfrozen slots regardless, so nothing crackable is lost.
- Full per-client tracking of concurrent exchanges on one BSSID is still out of
  scope (ADR-0115 left it so): this ADR protects the *first* formed pair, which is
  the lost-capture this closes, not multi-exchange accumulation.
- Creates §4 #59.
