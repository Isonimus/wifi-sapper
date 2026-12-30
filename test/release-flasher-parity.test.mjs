// Holds every shipped board env in lockstep across the release + web-flasher surfaces (ADR-0154).
// A board env in platformio.ini must appear in the release.yml build matrix (so a factory/OTA image is
// built and published for it), in a web/manifest-<env>.json and a web/index.html <option> (so the web
// flasher offers it), and have a web/boards/<env>.svg (so its art does not 404). Nothing checks this
// otherwise, so the surfaces drift: the StickS3 shipped as a supported board in v0.6.0 yet was absent from
// release.yml and every flasher surface (a release with no installable image for its headline board), and
// before that the atom_echo stable copy was omitted and 404'd a Pages deploy (slices/0102, LEDGER). This
// is the executable guard that makes the drift a red build, not a broken release. Runs on the node --test
// lane (ADR-0099), in the CI guards job and the pre-push mirror, since the doc linter does not read
// .github/ or web/ (§4 #26).

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync, readdirSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { dirname, join } from 'node:path';

const repoRoot = dirname(dirname(fileURLToPath(import.meta.url)));
const read = (...parts) => readFileSync(join(repoRoot, ...parts), 'utf8');
const sorted = (iterable) => [...iterable].sort();

/**
 * The shipped board envs: every `[env:<name>]` in platformio.ini that is a real board, i.e. not the
 * `native` host-test env and not a `*_testhooks` bench build (those ship no release image, §4 #4/#42).
 */
function shippedBoardEnvs() {
  const ini = read('platformio.ini');
  const envs = [...ini.matchAll(/^\[env:([a-z0-9_]+)\]/gm)].map((m) => m[1]);
  return new Set(envs.filter((e) => e !== 'native' && !e.endsWith('_testhooks')));
}

/** The envs in the release.yml build matrix (`- env: <name>` include entries). */
function releaseMatrixEnvs() {
  const yml = read('.github', 'workflows', 'release.yml');
  return new Set([...yml.matchAll(/^\s*-\s*env:\s*(\S+)/gm)].map((m) => m[1]));
}

/** The envs that have a web/manifest-<env>.json the flasher can hand to esp-web-tools. */
function webManifestEnvs() {
  return new Set(
    readdirSync(join(repoRoot, 'web'))
      .map((f) => /^manifest-(.+)\.json$/.exec(f))
      .filter(Boolean)
      .map((m) => m[1]),
  );
}

/**
 * The board envs offered by the web flasher's board picker: `<option value="<env>" data-chip=...>` in
 * index.html (the JS derives the manifest/art/spec from the option value, so the value IS the env key).
 */
function flasherOptionEnvs() {
  const html = read('web', 'index.html');
  return new Set([...html.matchAll(/<option value="([a-z0-9_]+)" data-chip=/g)].map((m) => m[1]));
}

/** The envs with a board-art SVG the flasher loads as ./boards/<env>.svg on selection. */
function boardArtEnvs() {
  return new Set(
    readdirSync(join(repoRoot, 'web', 'boards'))
      .map((f) => /^(.+)\.svg$/.exec(f))
      .filter(Boolean)
      .map((m) => m[1]),
  );
}

const SURFACES = {
  'release.yml build matrix': releaseMatrixEnvs,
  'web/manifest-<env>.json': webManifestEnvs,
  'web/index.html board <option>': flasherOptionEnvs,
  'web/boards/<env>.svg art': boardArtEnvs,
};

for (const [label, collect] of Object.entries(SURFACES)) {
  test(`every shipped board env is wired into ${label}, with no stale entry (ADR-0154)`, () => {
    const shipped = shippedBoardEnvs();
    const surface = collect();
    const missing = sorted([...shipped].filter((e) => !surface.has(e)));
    const stale = sorted([...surface].filter((e) => !shipped.has(e)));
    assert.deepEqual(
      { missing, stale },
      { missing: [], stale: [] },
      `${label} is out of sync with platformio.ini board envs.\n`
        + `  missing (a board env with no ${label} entry): ${missing.join(', ') || 'none'}\n`
        + `  stale (a ${label} entry for no board env): ${stale.join(', ') || 'none'}\n`
        + `Add or remove the entry so the release and the web flasher cover exactly the shipped boards.`,
    );
  });
}
