#!/usr/bin/env python3
"""Check that the newest pass in docs/BOOTLOG.md is finished, not just written.

AGENTS.md "Per-pass git commit": every pass ends with one commit made by
scripts/pass_commit.sh, with the message "pass <id>: <summary>". The same
checklist requires two records in the entry itself, because a pass that skipped
them is not finished:

  1. a `**Reference sweep.**` paragraph that names the sweep tool (every
     checkout in `third_party/refs/` is consulted on every pass), and a matching
     sweep section in `docs/BLOCKER-REFERENCES.md` for the pass id;
  2. a `**Reference comparison.**` paragraph that says what the reference
     emulator run did -- a `scripts/reference_probe.sh` run and
     `tools/frame_compare.py` diff, or, when the harness cannot run here, the
     reason and the comparison it fell back to.

This is the ctest case `pass_commit`, so all of it is part of the checklist
instead of an afterthought: append the BOOTLOG entry, commit, then run ctest.

Standard library only; it reads the repository and runs git.

  python3 scripts/check_pass_commit.py
"""
from __future__ import annotations

import hashlib
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BOOTLOG = ROOT / "docs" / "BOOTLOG.md"
BLOCKERS = ROOT / "docs" / "BLOCKER-REFERENCES.md"
README = ROOT / "README.md"
PROGRESS = ROOT / "docs" / "boot-progress.json"
DASHBOARD = re.compile(r"<!-- dashboard:begin -->(.*?)<!-- dashboard:end -->", re.S)
ENTRY = re.compile(r"^#{2,3} .*\(([a-z]{2})\)")


def newest_entry() -> tuple[str, str]:
    lines = BOOTLOG.read_text(encoding="utf-8").splitlines()
    starts = [i for i, line in enumerate(lines) if ENTRY.match(line)]
    if not starts:
        raise SystemExit("docs/BOOTLOG.md: no pass entry found")
    pid = ENTRY.match(lines[starts[-1]]).group(1)
    return pid, "\n".join(lines[starts[-1]:])


def section(text: str, title: str) -> str:
    """The body of a `**Title.**` paragraph that starts its own line.

    The anchor matters: an entry may *describe* these paragraphs (this script's
    rule is quoted in the (md) entry) and a bare substring match would grade that
    description instead of the record.
    """
    m = re.search(r"(?m)^\*\*" + re.escape(title) + r"\*\*(.*?)(?=\n\*\*|\n#{2,3} |\Z)",
                  text, re.S)
    return m.group(1).strip() if m else ""


def main() -> int:
    problems: list[str] = []
    try:
        inside = subprocess.run(["git", "rev-parse", "--is-inside-work-tree"],
                                cwd=ROOT, capture_output=True, text=True, check=True)
        if inside.stdout.strip() != "true":
            raise subprocess.CalledProcessError(1, "git")
    except (OSError, subprocess.CalledProcessError) as exc:
        print("pass_commit: not a git work tree (%s)" % exc, file=sys.stderr)
        return 1

    latest, entry = newest_entry()

    found = subprocess.run(["git", "log", "--grep=^pass %s:" % latest,
                            "--format=%h %s", "-1"],
                           cwd=ROOT, capture_output=True, text=True)
    if found.returncode != 0 or not found.stdout.strip():
        problems.append("no commit 'pass %s: ...' - run scripts/pass_commit.sh %s "
                        "\"<summary>\" after the BOOTLOG entry" % (latest, latest))
    else:
        print("commit:   %s" % found.stdout.strip())

    sweep = section(entry, "Reference sweep.")
    if len(sweep) < 80:
        problems.append("the %s entry has no substantive **Reference sweep.** paragraph"
                        % latest)
    elif "ref_search" not in sweep:
        problems.append("the %s sweep does not name tools/ref_search.py" % latest)
    else:
        print("sweep:    recorded (%d chars)" % len(sweep))

    blockers = BLOCKERS.read_text(encoding="utf-8") if BLOCKERS.exists() else ""
    if not re.search(r"^#{2,3} .*\(%s\)" % re.escape(latest), blockers, re.M):
        problems.append("docs/BLOCKER-REFERENCES.md has no sweep section for (%s)" % latest)
    else:
        print("blockers: sweep section for (%s)" % latest)

    comparison = section(entry, "Reference comparison.")
    if len(comparison) < 60:
        problems.append("the %s entry has no substantive **Reference comparison.** "
                        "paragraph" % latest)
    elif not any(tool in comparison for tool in ("reference_probe", "frame_compare")):
        problems.append("the %s comparison names neither scripts/reference_probe.sh nor "
                        "tools/frame_compare.py" % latest)
    else:
        print("compare:  recorded (%d chars)" % len(comparison))

    # A claim that the presented frame carries content is not a measurement of whether the frame
    # is *right*. AGENTS.md point 8: such an entry must carry the measured two-sided figures from
    # tools/frame_compare.py on a `frame diff:` line. The rule exists because (cv) reported the
    # loading screen from a frame whose own comparison reads 1,745 colours against the reference's
    # 1,449 best and a median lit of 0.0 % against 100.0 % (measured 2026-12-10 (cw)).
    if re.search(r"(?i)non-black|presented frame|carries the guest", entry):
        if not re.search(r"(?m)^\s*frame diff:.*colours.*lit", entry):
            problems.append("the %s entry claims presented-frame content but has no `frame diff:` "
                            "line: run tools/frame_compare.py against the reference capture and "
                            "record both sides' colours and lit percentage" % latest)
        else:
            print("framediff: recorded")

    # scripts/progress_image.py writes the dashboard block in README.md from the same
    # JSON and stamps it with that file's sha256. A mismatch means the page shows a
    # table the data has moved past, which is the drift this check exists to stop.
    if README.exists() and PROGRESS.exists():
        block = DASHBOARD.search(README.read_text(encoding="utf-8"))
        if not block:
            problems.append("README.md has no <!-- dashboard:begin --> block for the JSON table")
        else:
            inner = block.group(1)
            source = re.search(r"source sha256 ([0-9a-f]{64})", inner)
            stamp = re.search(r"block sha256 ([0-9a-f]{64})", inner)
            parts = inner.split("\n\n", 1)
            body = parts[1].rstrip("\n") if len(parts) == 2 else ""
            want_source = hashlib.sha256(PROGRESS.read_bytes()).hexdigest()
            want_body = hashlib.sha256(body.encode("utf-8")).hexdigest()
            if source is None or source.group(1) != want_source:
                problems.append("README.md: the dashboard block is older than docs/boot-progress.json "
                                "- run python3 scripts/progress_image.py")
            elif stamp is None or stamp.group(1) != want_body:
                problems.append("README.md: the dashboard block was edited by hand - edit "
                                "docs/boot-progress.json and run python3 scripts/progress_image.py")
            else:
                print("readme:   dashboard block matches the JSON")

    if problems:
        for problem in problems:
            print("pass_commit: %s" % problem, file=sys.stderr)
        return 1

    print("pass_commit: newest pass (%s) is committed, swept and compared" % latest)
    return 0


if __name__ == "__main__":
    sys.exit(main())
