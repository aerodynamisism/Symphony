#!/usr/bin/env python3
"""Search every third-party reference checkout for a blocker's code.

Read-only inspection tool (tools/ never writes build products). Its purpose is
procedural: every pass has to look at *all* references before working a blocker,
and a recorded miss is as valuable as a hit -- "no reference implements this"
is a finding that stops a wasted pass.

Usage:
    python3 tools/ref_search.py 'scePadOpen'
    python3 tools/ref_search.py --max 3 'SaveDataDialog' 'sceGnmSubmit'
    python3 tools/ref_search.py --repo shadPS4 'ajm_mp3'

The patterns are Python regular expressions, case-insensitive by default
(--case for a case-sensitive sweep). For every repository under
third_party/refs/ the tool prints the hits (path:line: text) or "not covered",
so the output can be pasted into docs/BLOCKER-REFERENCES.md verbatim.

The checkouts are git-ignored, so a fresh clone has none. When the directory is
missing or empty this tool provisions it once with scripts/fetch_refs.py and
then sweeps; a failed clone stops the sweep with the reason. `--no-fetch` keeps
the tool strictly read-only.
"""

import argparse
import os
import re
import subprocess
import sys

REF_DIR = os.path.join("third_party", "refs")
TEXT_EXT = {
    ".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx",
    ".rs", ".py", ".md", ".txt", ".cmake", ".mk", ".mak",
    ".s", ".asm", ".inc", ".json", ".yml", ".yaml",
}
SKIP_DIRS = {".git", "build", "out", "node_modules", "target", "__pycache__"}
MAX_BYTES = 4 * 1024 * 1024


def repos(ref_dir, fetch=True):
    def found():
        if not os.path.isdir(ref_dir):
            return []
        return sorted(
            d for d in os.listdir(ref_dir)
            if os.path.isdir(os.path.join(ref_dir, d)) and not d.startswith(".")
        )

    names = found()
    if names or not fetch:
        if not names:
            sys.exit(f"no reference checkouts at {ref_dir}/ (clone them there first)")
        return names

    print(f"ref_search: no reference checkouts at {ref_dir}/ - provisioning them with "
          "scripts/fetch_refs.py", file=sys.stderr)
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    done = subprocess.run([sys.executable, os.path.join("scripts", "fetch_refs.py")],
                          cwd=root)
    names = found()
    if done.returncode != 0 or not names:
        sys.exit("ref_search: the reference checkouts are missing and could not be "
                 "fetched (see scripts/fetch_refs.py)")
    return names


def scan(repo_path, regex, limit):
    hits = []
    for root, dirs, files in os.walk(repo_path):
        dirs[:] = [d for d in dirs if d not in SKIP_DIRS]
        for name in files:
            if os.path.splitext(name)[1].lower() not in TEXT_EXT:
                continue
            path = os.path.join(root, name)
            try:
                if os.path.getsize(path) > MAX_BYTES:
                    continue
                with open(path, "r", encoding="utf-8", errors="ignore") as f:
                    for lineno, line in enumerate(f, 1):
                        if regex.search(line):
                            hits.append((path, lineno, line.strip()[:160]))
                            if len(hits) >= limit:
                                return hits
            except OSError:
                continue
    return hits


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("patterns", nargs="+", help="regular expressions to search for")
    ap.add_argument("--max", type=int, default=2, help="hits per repository per pattern (default 2)")
    ap.add_argument("--repo", action="append", help="limit to these repositories (repeatable)")
    ap.add_argument("--case", action="store_true", help="case-sensitive match")
    ap.add_argument("--no-fetch", action="store_true",
                    help="do not provision third_party/refs/ when it is missing")
    args = ap.parse_args()

    names = repos(REF_DIR, fetch=not args.no_fetch)
    if args.repo:
        unknown = [r for r in args.repo if r not in names]
        if unknown:
            sys.exit(f"unknown reference(s): {', '.join(unknown)}; present: {', '.join(names)}")
        names = args.repo

    flags = 0 if args.case else re.IGNORECASE
    for pattern in args.patterns:
        try:
            regex = re.compile(pattern, flags)
        except re.error as exc:
            sys.exit(f"bad pattern {pattern!r}: {exc}")
        print(f"### {pattern}")
        missing = []
        for name in names:
            hits = scan(os.path.join(REF_DIR, name), regex, args.max)
            if not hits:
                missing.append(name)
                continue
            for path, lineno, text in hits:
                rel = os.path.relpath(path, os.path.join(REF_DIR, name))
                print(f"  {name}: {rel}:{lineno}: {text}")
        if missing:
            print(f"  NOT COVERED by: {', '.join(missing)}")
        print()
    return 0


if __name__ == "__main__":
    sys.exit(main())
