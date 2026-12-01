---
id: '0137'
title: "Dependabot github-actions bumps auto-merge on green, gated by main branch protection with admin bypass"
type: architecture
status: accepted
date: 2026-12-01
supersedes: []
superseded_by: []
---

## Context

This repo cuts a release by pushing a `v*` tag directly to `main` (ADR-0095), and the
maintainer commits to `main` directly: there is no pull-request flow for the owner's own work.
Dependabot tracks exactly one ecosystem here, github-actions (`.github/dependabot.yml`,
ADR-0051: the PlatformIO platform and libraries are pinned in `platformio.ini`, which Dependabot
cannot parse, and there is no pip manifest). Every such bump, even a trivially-green one, needed
a manual look and a manual merge: `actions/cache` v4 -> v6 (PR #5) is the motivating case, a
major bump CI proved green that still sat waiting for a click.

The goal: a green github-actions bump merges itself, with no disruption to the direct-push
release flow. GitHub's native auto-merge is the mechanism, but it needs two things to mean
"green": the repo setting `allow_auto_merge`, and a **green gate**. Auto-merge waits only for
**required status checks**, which come from branch protection; with no required checks, enabling
auto-merge merges immediately (nothing to wait for), which is not "green" at all. So honouring
"green" requires protecting `main` with required checks.

Protecting `main` raises the obvious hazard: required status checks apply to direct pushes too,
and a required pull-request review would forbid them outright, so a naive protection would break
the ADR-0095 direct-push-and-tag release flow.

## Decision

1. **Repo settings:** `allow_auto_merge: true` and `delete_branch_on_merge: true` (so merged
   Dependabot branches self-clean).

2. **Branch protection on `main`**, configured to gate the bot while leaving the owner's direct
   pushes untouched:
   - `required_status_checks.contexts`: `guards`, `native`, `cppcheck`, `cardputer`,
     `m5stickc_plus2`, `t_embed`, `cyd_3248s035c`, `atom_echo`, `Analyze C/C++` (CodeQL) — the
     full per-PR CI set, so "green" means every board build, the native unit suite, the doc/
     privacy/parity guards, cppcheck, and the CodeQL scan passed.
   - `required_status_checks.strict: false` — do not force an up-to-date (rebased) branch; the
     direct-push history is near-linear and a strict gate would only add churn.
   - `enforce_admins: false` and `required_pull_request_reviews: null` — the owner (an admin)
     bypasses the protection, so direct pushes and `v*` tags to `main` keep working exactly as
     ADR-0095 needs. The protection therefore governs only the **non-admin** actor, i.e. the
     Dependabot bot's auto-merge, which waits for green.

3. **Workflow `.github/workflows/dependabot-auto-merge.yml`** (`on: pull_request`, scoped to
   `github.actor == 'dependabot[bot]'`): it reads `dependabot/fetch-metadata` and runs
   `gh pr merge --auto --squash` for a bump that is semver-minor, semver-patch, OR the
   github_actions ecosystem (which here, with majors included, is every bump Dependabot opens).
   It **only enables** auto-merge; it never merges directly, so the branch protection stays the
   single green gate with no weaker second path. A Dependabot-triggered workflow gets a read-only
   `GITHUB_TOKEN` by default, so the job declares `contents: write` + `pull-requests: write`; it
   checks out and runs no PR code, so those scopes on the `pull_request` trigger carry no
   code-execution risk.

**Majors are included on purpose.** An action major can carry a breaking change (a runner-runtime
or API bump), but CI is the safety net: a breaking bump reds one of the nine required checks and
auto-merge never fires. A bump CI cannot vouch for stays a manual review by construction, so
there is no value in excluding majors a priori, and real value in letting a green major (like the
`cache` v4 -> v6 that prompted this) merge itself.

## Consequences

- A github-actions bump that goes green merges itself (squash, branch auto-deleted); a red or
  still-pending one holds the PR open for a human. The maintainer's involvement drops to the
  bumps CI actually flags.
- **The authoritative config lives in GitHub settings, not in this repo** — ungreppable,
  unreviewable, and lost on a settings reset. That is the ADR-0005 hazard, so this ADR records
  the exact required-check list and the three protection flags above, so the protection is
  reconstructable from the repo if the settings are ever lost or need re-applying.
- `enforce_admins: false` is a deliberate trade: a direct push to `main` is not itself *blocked*
  by CI for the owner (CI still runs on the push, it just does not gate the admin). This is the
  price of keeping the ADR-0095 direct-push release flow; the owner carries the discipline the
  protection would otherwise enforce. A future reader must **not** flip `enforce_admins` on (it
  would block the release push and tag) and must **not** drop the required checks (it would
  un-gate auto-merge, which would then merge a Dependabot PR on no checks at all).
- No §4 standing-invariant row is added: nothing here is machine-checkable. The linter does not
  read `.github/` (§4 #26), and the branch protection is out-of-repo entirely, so this is a
  recorded decision, not an enforced invariant. Its enforcement is this ADR plus review.
- Scope is unchanged from ADR-0051: this adds a merge path for Dependabot PRs, it does not touch
  the CI `guards` job or any other gate those ADRs established. If Dependabot ever gains a second
  ecosystem here, the minor/patch arm already covers it, but a review should decide whether that
  ecosystem's majors deserve the same auto-merge trust github-actions gets.
