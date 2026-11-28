// Holds the CI-pinned cppcheck version equal to the version documented for local development
// (ADR-0136). The cppcheck gate (ADR-0051) is reproducible only when CI and a developer's machine
// run the same analyzer: an unpinned apt install drifted them apart and twice red a green build in
// one day on correct code. The pin lives once in .github/workflows/ci.yml as CPPCHECK_VERSION; the
// README's "Building & verifying" section tells a developer which version to install for a matching
// verdict. If a bump moves the CI pin but not the documented version (or the reverse), the parity
// this ADR protects silently re-opens, so this test fails the build with a message that says so.
//
// The linter does not read .github/ (CLAUDE.md §4 #26), so this guard lives on the node --test lane
// (ADR-0099), the same place test/read-set.test.mjs reads the hook source. Run by the CI guards job
// and the pre-push mirror.

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { dirname, join } from 'node:path';

// Repo root is the parent of this file's directory (test/). Resolving from the file rather than
// process.cwd() lets the test run from anywhere: CI, the pre-push hook, or a manual node --test.
const repoRoot = dirname(dirname(fileURLToPath(import.meta.url)));

// The authoritative pin: the cppcheck job's `CPPCHECK_VERSION: "X.Y.Z"` env in the CI workflow.
function ciPinnedVersion() {
  const ci = readFileSync(join(repoRoot, '.github', 'workflows', 'ci.yml'), 'utf8');
  const match = ci.match(/CPPCHECK_VERSION:\s*"([0-9]+\.[0-9]+\.[0-9]+)"/);
  assert.ok(
    match,
    'could not find `CPPCHECK_VERSION: "X.Y.Z"` in .github/workflows/ci.yml — the cppcheck job was '
      + 'restructured; update this test to match (ADR-0136).',
  );
  return match[1];
}

test('the README documents the exact cppcheck version CI pins (ADR-0136)', () => {
  const version = ciPinnedVersion();
  const readme = readFileSync(join(repoRoot, 'README.md'), 'utf8');
  assert.ok(
    readme.includes(`cppcheck ${version}`),
    `README.md must document the pinned local-dev cppcheck version as "cppcheck ${version}" (the `
      + `version CI pins in .github/workflows/ci.yml), so local and CI verdicts agree. Update the `
      + `"Building & verifying" section when bumping CPPCHECK_VERSION (ADR-0136).`,
  );
});
