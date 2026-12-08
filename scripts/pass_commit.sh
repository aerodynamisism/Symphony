#!/usr/bin/env bash
# Make the per-pass safety commit (AGENTS.md "Per-pass git commit").
#
# Usage: scripts/pass_commit.sh <pass-id> "<one-line summary>"
#
# Rules enforced here and by scripts/check_pass_commit.py (ctest pass_commit):
#   * the pass id must already be the newest '## <date> (<id>)' entry at the
#     end of docs/BOOTLOG.md (the record is written before the commit, never
#     after);
#   * everything in the working tree is committed in one commit, so any pass
#     can be reverted or bisected with plain git;
#   * the message starts with "pass <id>: " so 'git log --grep pass<id>' finds
#     it, which is exactly the check ctest pass_commit runs.
#
# The user's game dump (CUSA00743/, DLC/), the reference checkouts, build trees
# and derived output are ignored by .gitignore and are never committed here.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

if [ "$#" -lt 2 ]; then
    echo "usage: $0 <pass-id> \"<one-line summary>\"" >&2
    exit 2
fi
PASS_ID="$1"
shift
SUMMARY="$*"

case "$PASS_ID" in
    [a-z][a-z]) ;;
    *) echo "refusing: pass id '$PASS_ID' is not two lowercase letters (BOOTLOG ids)" >&2; exit 2 ;;
esac

if ! git rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    echo "refusing: $ROOT is not a git work tree" >&2
    exit 1
fi

NEWEST="$(grep -oE '^#{2,3} .*\([a-z][a-z]\)' docs/BOOTLOG.md | tail -1 | sed -E 's/.*\(([a-z][a-z])\)/\1/')"
if [ "$NEWEST" != "$PASS_ID" ]; then
    echo "refusing: newest BOOTLOG.md pass is '$NEWEST', not '$PASS_ID'." >&2
    echo "         append the pass entry to docs/BOOTLOG.md first, then commit." >&2
    exit 1
fi

# The dashboard is rendered from the JSON, so a stale picture is a lying record:
# refuse the commit until scripts/progress_image.py has written the newer PNG.
if [ -f docs/boot-progress.json ] && [ -f docs/boot-progress.png ] &&
   [ docs/boot-progress.json -nt docs/boot-progress.png ]; then
    echo "refusing: docs/boot-progress.png is older than the JSON it renders." >&2
    echo "         run python3 scripts/progress_image.py first (it must succeed)." >&2
    exit 1
fi

if git log --grep="^pass ${PASS_ID}:" --format="%h %s" -1 | grep -q .; then
    echo "pass ${PASS_ID} already has a commit:" >&2
    git log --grep="^pass ${PASS_ID}:" --format="  %h %s" -1 >&2
    exit 1
fi

git add -A
if git diff --cached --quiet; then
    echo "warning: nothing to commit; recording the pass marker anyway" >&2
    git commit --allow-empty -m "pass ${PASS_ID}: ${SUMMARY}" --quiet
else
    git commit -m "pass ${PASS_ID}: ${SUMMARY}" --quiet
fi

echo "committed:"
git log --format="  %h %s" -1
if [ -n "$(git status --porcelain)" ]; then
    echo "warning: working tree is not clean after the pass commit:" >&2
    git status --porcelain >&2
    exit 1
fi
echo "working tree clean; revert or bisect this pass with git as needed."
