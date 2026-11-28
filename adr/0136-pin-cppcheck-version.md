---
id: '0136'
title: "CI builds a pinned cppcheck from source, single-sourced and parity-checked against local dev"
type: architecture
status: accepted
date: 2026-11-28
supersedes: []
superseded_by: []
---

## Context

The `cppcheck` CI job (ADR-0051, the static-analysis gate over our own `src/`) installed its
analyzer with `sudo apt-get update && sudo apt-get install -y cppcheck`, so it ran whatever version
the `ubuntu-latest` runner image happened to ship that day. A runner-image refresh therefore bumps
the analyzer with no change on our side, and a cppcheck release can rename or add a check id. When
that happens an in-source `// cppcheck-suppress <id>` stops matching, or a newly-added
over-approximating check fires on correct code, and a green build turns red with nothing in the diff
to explain it.

This is not hypothetical and not rare. On 2026-11-27 the runner's cppcheck renamed the cross-object
pointer-subtraction check `comparePointers` to `subtractPointers`, so the existing suppression on the
x509-bundle length idiom in `src/surface/webhook_transport_esp32.cpp` stopped matching and failed the
job, though nothing had touched that file since slice-0052. Hours later, on 2026-11-28, the **same**
unpinned bump surfaced a **second** false positive: `uninitvar` on the solicit injector's nested
`transmitSolicitFrame(frame, buildAuthRequest(frame, ...))` call, an argument-evaluation-order
over-approximation on code that is correct. Two false positives from one toolchain bump in a single
day, each costing a diagnosis-and-fix cycle against correct code.

The measured aggravator is a version gap between the two places cppcheck runs. The local development
cppcheck is **2.13.0** and reproduces **neither** false positive; only the newer, unpinned CI
analyzer does. So the gate's verdict depends on where it runs, the drift is invisible until a push
goes red, and a local `cppcheck` run cannot pre-empt it because it is a different analyzer.

cppcheck publishes no official prebuilt Linux binary (only a Windows installer), its exact apt
version string is dropped from the mirror over time and differs per Ubuntu release, and a third-party
container would trade one unpinned dependency for another maintainer's build. A source tag is the one
artifact cppcheck actually pins: `danmar/cppcheck` tag `2.13.0` is immutable, builds with cmake and a
C++ compiler and nothing heavier, and reproduces our local analyzer exactly.

## Decision

1. **CI builds cppcheck from a pinned source tag, it no longer apt-installs it.** The `cppcheck` job
   clones `danmar/cppcheck` at the tag in `CPPCHECK_VERSION`, builds it with cmake to a prefixed
   install, and runs that binary. This supersedes the `apt-get install -y cppcheck` step of the
   ADR-0051 gate (the gate, its severity, and its `src/`-only scope are unchanged; only how the
   analyzer is obtained changes).

2. **The pinned version is 2.13.0, the exact version local development already runs.** Pinning CI to
   the local version closes the parity gap by construction: the gate now returns the same verdict in
   CI and on a developer's machine, so a false positive can be reproduced and suppressed locally
   before a push, never discovered only when CI goes red.

3. **`CPPCHECK_VERSION` is the single source of truth, and a bump is a deliberate edit.** The version
   lives once, as the `cppcheck` job's `env.CPPCHECK_VERSION`. Moving off 2.13.0 is a one-line change
   to that value (and the matching local-dev version), reviewed like any other, never a surprise
   delivered by a runner-image refresh. The build is cached on the version plus the runner image, so
   the compile cost (~1-2 minutes) is paid only on a first build or a genuine toolchain change, not
   every run, and a runner-image bump rebuilds against the current glibc rather than running a stale
   binary.

4. **Local dev runs the identical check through `npm run cppcheck`.** The script invokes cppcheck
   with byte-identical flags to the CI step against whatever cppcheck is on `PATH`, so reproducing
   the gate locally is one command. The pinned version to install for a matching verdict (2.13.0) is
   documented in the README's "Building & verifying" section beside the script.

5. **CI-version and documented-local-version drift is machine-checked, not trusted.** A node-test-lane
   guard (`test/cppcheck-version.test.mjs`, run by the `guards` job and the `pre-push` mirror) reads
   `CPPCHECK_VERSION` from `.github/workflows/ci.yml` and fails unless the README documents that exact
   version. The parity this ADR exists to protect cannot silently re-open: a bump that updates CI but
   not the documented local version reds the build with a message that says so. The linter does not
   read `.github/` (CLAUDE.md §4 #26), so this guard lives on the test lane, the same place the
   ADR-0099 read-set equality guard reads the hook source.

## Consequences

- The gate's verdict is now deterministic and reproducible. A future false positive is diagnosed once,
  locally, and suppressed in-source (the ADR-0051 discipline: suppress the specific id, never loosen
  the gate), instead of being diagnosed blind from a CI log on code that has not changed.
- A new standing invariant (CLAUDE.md §4 #57) records that the CI analyzer stays pinned and
  single-sourced, and that the pin and the documented local version move together, so a later reader
  does not "simplify" the source build back to an unpinned `apt-get install cppcheck` (which reopens
  exactly the drift this ADR closed) nor let the two version mentions diverge.
- The compile cost is bounded by the cache to first-run-and-real-bumps only. If the first-build time
  ever becomes a concern, the lever is a cache warm or a prebuilt-binary vendor decision, recorded as
  a superseding ADR, not a silent return to the apt install.
- A developer who runs `npm run cppcheck` on a cppcheck other than 2.13.0 may see a verdict that
  differs from CI. That is the documented reason to pin the local install to 2.13.0; it is a
  parity note, not a defect, and the same class of difference the pin removed from CI.
- This closes the LEDGER's deferred cppcheck-pinning item. The field question of whether to later move
  to a prebuilt binary (trading a reproducible source build for a faster, trust-dependent artifact) is
  not carried forward: the source build is the decision, and a change to it is a new ADR.
