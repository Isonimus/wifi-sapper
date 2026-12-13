#!/bin/sh
# This repo's own commit-time check, run by the vendored pre-commit hook after stele's checks
# (stele:ADR-0034). It lives here, not in .claude/hooks/pre-commit, because that file is
# vendored and `/init-method --update` overwrites it: kept there, this guard was deleted by the
# 0.6.0 update.
#
# $1 is the tree the commit will record, $2 the hook's extraction of it (which holds the
# committed scripts/). Both come from the commit, never the working tree (stele:ADR-0018).

set -e

tree=$1
staged=$2

# ADR-0049, not a stele checker: on-air artifacts must carry no real BSSID or MAC-derived
# SoftAP name. Runs the COMMITTED scanner against the COMMITTED artifacts, NOT the working
# tree: a staged-real / working-tree-clean split would otherwise slip a real identifier past it
# (see ADR-0049's 2026-09-21 amendment). Artifacts are extracted here rather than added to the
# hook's read scope, so that list stays equal to the linter's. PNG/binary artifacts are a known
# unscannable gap (redaction at the verify source is the fix, tracked in LEDGER.md).
# `npm run check:artifact-privacy` scans the working tree for interactive use.
if git cat-file -e "$tree:artifacts" 2>/dev/null; then
  if [ ! -f "$staged/scripts/check-artifact-privacy.mjs" ]; then
    echo "pre-commit: scripts/check-artifact-privacy.mjs is not in the commit, cannot guard artifacts." >&2
    echo "            Stage the guard." >&2
    exit 1
  fi
  git archive "$tree" -- artifacts | tar -x -C "$staged"
  node "$staged/scripts/check-artifact-privacy.mjs" "$staged"
fi
