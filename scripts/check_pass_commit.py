#!/usr/bin/env python3
"""Fail when the newest pass in docs/BOOTLOG.md has no git commit.

AGENTS.md "Per-pass git commit": every pass ends with one commit made by
scripts/pass_commit.sh, with the message "pass <id>: <summary>". This check is
the ctest case `pass_commit`, so the commit is part of the pass checklist
instead of an afterthought: append the BOOTLOG entry, commit, then run ctest.

Standard library only; it reads the repository and runs git.

  python3 scripts/check_pass_commit.py
"""
from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BOOTLOG = ROOT / "docs" / "BOOTLOG.md"
ENTRY = re.compile(r"^#{2,3} .*\(([a-z]{2})\)")


def newest_pass() -> str:
    ids = [m.group(1) for m in (ENTRY.match(l) for l in
                                BOOTLOG.read_text(encoding="utf-8").splitlines()) if m]
    if not ids:
        raise SystemExit("docs/BOOTLOG.md: no pass entry found")
    return ids[-1]


def main() -> int:
    try:
        inside = subprocess.run(["git", "rev-parse", "--is-inside-work-tree"],
                                cwd=ROOT, capture_output=True, text=True, check=True)
    except (OSError, subprocess.CalledProcessError) as exc:
        print("pass_commit: not a git work tree (%s)" % exc, file=sys.stderr)
        return 1
    if inside.stdout.strip() != "true":
        print("pass_commit: not a git work tree", file=sys.stderr)
        return 1

    latest = newest_pass()
    found = subprocess.run(["git", "log", "--grep=^pass %s:" % latest,
                            "--format=%h %s", "-1"],
                           cwd=ROOT, capture_output=True, text=True)
    if found.returncode != 0 or not found.stdout.strip():
        print("pass_commit: no commit 'pass %s: ...' found - run "
              "scripts/pass_commit.sh %s \"<summary>\" after the BOOTLOG entry"
              % (latest, latest), file=sys.stderr)
        return 1

    print("pass_commit: newest BOOTLOG pass (%s) is committed: %s"
          % (latest, found.stdout.strip()))
    return 0


if __name__ == "__main__":
    sys.exit(main())
