---
id: '0154'
title: "Board-env to release/flasher parity is executable"
type: architecture
status: accepted
date: 2026-12-30
supersedes: []
superseded_by: []
---

## Context

Adding a supported board means wiring the same board key into several surfaces that no single change
touches together: the PlatformIO env in `platformio.ini`, the `release.yml` build matrix (so a factory +
OTA image is built, dio-guarded, and published for it), and three web-flasher surfaces served from Pages,
`web/manifest-<env>.json`, a `<option>` in `web/index.html`, and a `web/boards/<env>.svg` the picker loads.
Nothing checked that these stay in lockstep, so they drifted:

- The M5Stack StickS3 (`m5stick_s3`) shipped as a supported board in v0.6.0, its first factory image the
  headline of the release, yet it was absent from the `release.yml` matrix **and** all three flasher
  surfaces. Tagging would have cut a release whose marquee board had no installable image, and whose
  flasher never listed it. Caught only by reading the release pipeline by hand while preparing the tag.
- Before that, the `atom_echo` stable-copy upload was hand-listed and the fifth board was missed, so the
  first Pages deploy 404'd fetching its factory image (slices/0102, LEDGER). The glob fixed that one
  symptom, but not the class: a surface that must enumerate every board by hand drifts the next time a
  board is added.

A rule enforced by memory holds until the first busy afternoon (this file's §2). The board-to-surface
coverage is mechanically checkable, so it gets a check rather than a note.

## Decision

A `node --test` guard, `test/release-flasher-parity.test.mjs`, holds the shipped board set equal across
every mechanically-enumerable release and flasher surface. The shipped set is every `[env:<name>]` in
`platformio.ini` that is not the `native` host-test env and not a `*_testhooks` bench build (neither ships
a release image, §4 #4/#42). The guard asserts that set equals, with **no missing and no stale** entry,
each of:

1. the `release.yml` build-matrix `env:` values,
2. the `web/manifest-<env>.json` files,
3. the `web/index.html` board-picker `<option value="<env>">` values,
4. the `web/boards/<env>.svg` art files.

Equality in both directions: a new board with an unwired surface reds the build (the drift this closes),
and a surface entry for a removed board reds it too (so a deleted board cannot leave a dangling manifest or
a 404-ing option). The guard runs on the existing `node --test` lane (ADR-0099), which the CI `guards` job
and the `pre-push` hook both run, because the doc linter does not read `.github/` or `web/` (§4 #26), so
this is the same class of check as the read-set (§4 #43) and cppcheck-version (§4 #57) guards that lane
already carries.

The README "Supported boards" table is **not** machine-guarded here: it is prose, and parsing a markdown
table for board rows is brittle for little gain over the four structured surfaces above. Keeping it in step
stays a review responsibility (`/wrap-up`), noted so a future reader does not assume the guard covers it.

## Consequences

- Adding a board is now a checklist the build enforces: wire the four surfaces or the `node --test` lane
  fails locally (pre-push) and in CI before a tag is ever cut. Removing a board forces cleaning them.
- The guard reads structure, not intent: it proves a board is *present* in each surface, not that its
  matrix `chip`/`boot_offset`/`flash_size` are correct (that is ADR-0095's dio guard at tag time) nor that
  its manifest `chipFamily` or its art are right (photographic/eyes-on). It closes the whole-board-omission
  drift, which is the failure that actually shipped, not a per-field typo.
- The same commit that adds this guard also wires the StickS3 into all four surfaces (and the README table)
  so the guard passes on introduction; this is the ADR landing with the code that obeys it, as a §4 row
  requires.
