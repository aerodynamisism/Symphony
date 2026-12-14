#!/usr/bin/env python3
"""Clone the third-party reference checkouts that the pass sweep needs.

`third_party/refs/` is git-ignored (AGENTS.md: reference trees are read, never
committed), so a fresh clone of this repository has none of them, and the
reference sweep cannot run. This script provisions exactly the checkouts
`docs/REFERENCES.md` names, shallow (`--depth 1`), into `third_party/refs/<name>`.
An existing checkout is never touched, never updated and never removed.

`tools/ref_search.py` calls this automatically when the directory is missing or
empty, so a sweep on a fresh clone fetches its references and then runs.

  python3 scripts/fetch_refs.py             # clone what is missing
  python3 scripts/fetch_refs.py --check     # report only, clone nothing
  python3 scripts/fetch_refs.py --only shadPS4 Kyty

Exit: 0 when every checkout is present, 1 when one is missing (--check) or a
clone failed.
"""
from __future__ import annotations

import argparse
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
REF_DIR = ROOT / "third_party" / "refs"

# The URLs observed on the checkouts already on this machine, one per row of the
# "Local reference checkouts" table in docs/REFERENCES.md. Keep this list in step
# with that table: a pass that adds a reference adds it here in the same change.
REPOS = [
    ("bbport", "https://github.com/deadinside28/bloodborne_pc"),
    ("ChonkyStation4", "https://github.com/liuk7071/ChonkyStation4"),
    ("EmuFive", "https://github.com/blue0x1/EmuFive"),
    ("fpPS4", "https://github.com/red-prig/fpPS4"),
    ("GPCS4", "https://github.com/Inori/GPCS4"),
    ("Kyty", "https://github.com/InoriRus/Kyty"),
    ("liborbis", "https://github.com/orbisdev/liborbis"),
    ("obliteration", "https://github.com/obhq/obliteration"),
    ("oosdk_libraries", "https://github.com/OpenOrbis/oosdk_libraries"),
    ("opengnm", "https://github.com/PS4-OpenGNM/opengnm"),
    ("opengnm-stack", "https://github.com/PS4-OpenGNM/opengnm-stack"),
    ("OrbisGL", "https://github.com/marcussacana/OrbisGL"),
    ("orbital-qemu", "https://github.com/AlexAltea/orbital-qemu"),
    ("peggle2recomp", "https://github.com/Tacitts/Peggle2Recomp"),
    ("PopCapFramework", "https://github.com/PeggleCommunity/PopCapFramework"),
    ("resogun-recomp", "https://github.com/rcostanza/resogun-recomp"),
    ("RyGT", "https://github.com/RyGT-Team/RyGT"),
    ("Ryty", "https://github.com/aarvsn/Ryty"),
    ("shadPS4", "https://github.com/shadps4-emu/shadPS4"),
    ("uplift", "https://github.com/idc/uplift"),
    ("vulkan-ps4", "https://github.com/PS4-OpenGNM/vulkan-ps4"),
]


def present(name: str) -> bool:
    return (REF_DIR / name).is_dir()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0],
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--check", action="store_true",
                    help="report which checkouts are missing; clone nothing")
    ap.add_argument("--only", nargs="+", metavar="NAME",
                    help="provision only these rows of the reference table")
    args = ap.parse_args()

    wanted = REPOS
    if args.only:
        known = {name for name, _ in REPOS}
        unknown = [n for n in args.only if n not in known]
        if unknown:
            raise SystemExit("unknown reference(s): %s; known: %s"
                             % (", ".join(unknown), ", ".join(sorted(known))))
        wanted = [row for row in REPOS if row[0] in args.only]

    missing = [name for name, _ in wanted if not present(name)]
    if args.check:
        for name, url in wanted:
            print("%-18s %s" % (name, "present" if present(name) else "MISSING " + url))
        print("%d missing of %d" % (len(missing), len(wanted)))
        return 1 if missing else 0

    if not missing:
        print("references: all %d checkouts are present under third_party/refs/"
              % len(wanted))
        return 0

    REF_DIR.mkdir(parents=True, exist_ok=True)
    failed: list[str] = []
    for name, url in wanted:
        if present(name):
            continue
        dest = REF_DIR / name
        print("cloning %s <- %s" % (name, url), flush=True)
        done = subprocess.run(
            ["git", "clone", "--depth", "1", "--quiet", url, str(dest)],
            cwd=ROOT, text=True, capture_output=True)
        if done.returncode != 0:
            hint = done.stderr.strip().splitlines()[-1] if done.stderr.strip() else ""
            print("  failed: %s" % hint, file=sys.stderr)
            failed.append(name)
            # A half-written directory would make a later run think it exists.
            if dest.is_dir() and not (dest / ".git").exists():
                subprocess.run(["rm", "-rf", str(dest)])
            continue
        print("  done")

    total = len(wanted)
    print("references: %d of %d checkouts present under third_party/refs/"
          % (total - len(failed), total))
    if failed:
        print("could not clone: %s (check network access and the URL)" % ", ".join(failed),
              file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
