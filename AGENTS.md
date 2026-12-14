# Project instructions

Symphony (Peggle 2 Ps4 Recomp) — Peggle 2 for PS4, `CUSA00743`. Read [README.md](README.md) and
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) before changing anything structural.

## Ground rules

- **Bring your own dump.** `Game/CUSA00743/` (the dump) and `Game/DLC/` (the add-ons) are the user's own
  game data. Never commit them, never copy bytes out of them into the repository (no `eboot.bin`,
  no `main.rsb`, no extracted textures, no disassembly dumps checked in), and never write tooling
  that downloads or decrypts game content. **Owner change, 2026-12-11:** Ghidra is part of the
  toolchain, so work read out of the guest image lives under `analysis/`: the decompiled text
  (`analysis/decompiled/`, small, committed and diffable) is tracked, and the Ghidra project database
  (`analysis/ghidra/`, 133 MB) and the converted image (`analysis/eboot.elf`) are ignored because
  `scripts/ghidra.sh import` rebuilds both from the dump in minutes. `Game/` is still never committed.
- **English only** in code, comments, docs and commit messages.
- **Docs are the spec.** If you change a decision (a module's behaviour, a memory model, an
  environment variable), update the matching file in `docs/` in the same change. A design note
  that no longer matches the code is a bug.
- **No invented facts.** Behaviour of a PS4 library function is either implemented from an
  observed call, documented in `docs/MODULES.md` with its evidence, or marked `unknown`. Do not
  stub a returning-zero function and call it done; `docs/MODULES.md` has an "unknown" status for
  exactly that reason.
- **Do not rewrite `gpu/` from scratch.** It is planned as a vendored derivative of shadPS4's
  video core (as bbport did). Keep upstream licence headers and record local changes in
  `gpu/VENDOR.txt`.

## Gate 3 status (owner's gate) — NOT MET

Recorded 2026-12-12 (pass (jb)); supersedes (ft), whose capture was the atlas sheet. The presented
frame's own image **is** the title screen: `out/jb1/frame-0000.png` (flip 430) shows the wordmark, the
rainbow, the sunburst and the PLAY pill, viewed with `cloud_read_image`. The open gap is fidelity, not
content. `tools/frame_compare.py out/jb1 --against out/ref-reference/frames` reads the port at median
1,628 colours and 99.7 % lit against the reference's median 1,361 at 100.0 % (colour ratio 0.836), and
the port's frame holds 0.44 % pure-black pixels in two left-edge corner triangles against the
reference's 0.00 %. The label in the pill reads three glyphs because the guest submits three
(`out/logs/jb7.log`, `[census]` of the label's own draws), so that is upstream of the composition.

Do not write Gate 3 as met until a captured frame's own image matches the reference: black at or near
0.00 % and the colour comparison at 1.0 on a phase-matched flip. The per-flip composition allowance
(`P2_GPU_COMPOSE_BUDGET_MB`, measured in (ft)) no longer selects the picture: presented surfaces and
the surfaces the presenter reads are exempt from it (`libgnmdriver.c`, the budget gate).

## Performance and platform floor

- **60 fps, stable.** Every frame path (`gpu/`, composition, present) targets a locked 60 fps at
  1080p on the floor hardware below, and the flip rate in `docs/BOOTLOG.md` is the measurement. A
  feature that cannot hold 60 fps there is not done, whatever its dashboard row says.
- **All shaders compiled before the loading screen ends.** Startup precompiles every pipeline the
  title and front-end path can need (shader modules, pipeline layout, descriptor sets) and warms a
  pipeline cache that is reused on later runs; the count is printed. No presented frame may compile
  a shader or create a pipeline: a single-frame stall is a bug, not a warm-up.
- **Floor hardware (minimum required specs):** a Vulkan 1.2 GPU with **6 GB of VRAM** and
  **5 GB of system RAM**, at 1080p60. The GTX 1080 Ti (Pascal, 11 GB) and the Steam Deck (AMD
  RDNA2, 16 GB shared) are the reference machines. Anything that needs more — bindless, mesh
  shaders, hardware ray tracing, more than 6 GB of VRAM — stays optional and off by default.

## Copy, don't rewrite

- When a checkout in `third_party/refs/` already implements the behaviour, **copy it** and adapt
  only the interface. Keep its licence header and record origin and local deltas in
  `gpu/VENDOR.txt` or beside the file.
- A local implementation may be **replaced** by a vendored upstream one when the upstream is stable
  and covers the same behaviour. Record the replacement in that pass's `docs/BOOTLOG.md` entry and
  delete the superseded code instead of keeping both.
- Writing new code is the last resort, for behaviour no reference covers, and the pass entry says
  which references were checked (the reference sweep already requires that).

## Languages and layout

- `src/` — C11. The runtime is plain C on purpose: it is called from game code through function
  pointers and must not pull in C++ runtime assumptions.
- `gpu/` — C++20 + Vulkan, mirrors shadPS4's layout (command processor, GCN decode, shader
  frontend/backend, renderer, platform).
- `scripts/`, `tools/` — Python 3.10+, standard library only. `tools/` is read-only inspection;
`scripts/` writes build products into `work/` and frame pictures into `out/frames/`. One deliberate exception: `scripts/progress_image.py`
writes `docs/boot-progress.png`, because that image is documentation rendered from
`docs/boot-progress.json`. That script, and only that script, uses Pillow and a system TrueType
face (Liberation Sans, metric-compatible with Arial, with DejaVu as the fallback): the dashboard
is the first thing a reader sees and has to read as a professional document, which a hand-written
bitmap font cannot do. A missing Pillow fails the script with the install line, never silently.
- Names: PS4 API implementations live in `src/runtime/modules/<Name>.c` and are named after the
  real export (`sceKernelMapDirectMemory`), so a stack trace and the library documentation agree.

## Where the truth lives

This file is the stable contract: how work is done, not what the current blocker is. The
measured state lives in `docs/`, one file per question, and nothing is duplicated into this
file:

| File | Holds |
| --- | --- |
| `docs/BOOTLOG.md` | Append-only log of what each `p2boot` run did: the command, its exit status, the exact stop, the counts, and what changed since the previous entry. |
| `docs/boot-progress.json` | Single source of truth for the layer percentages, each layer's one-line evidence and gap, the gate count, the stop sentence and the phase states. |
| `docs/boot-progress.png` | Rendered from that JSON only, by `scripts/progress_image.py`. |
| `docs/ROADMAP.md` | Phase states and exit criteria. |
| `docs/MODULES.md` | Per-module behaviour with the observed call that justifies it, or `unknown`. |
| `docs/BLOCKER-REFERENCES.md` | Per blocker, which `third_party/refs/` checkout implements it (file:line), and the recorded sweeps with their hits and misses. |
| `docs/REFERENCES.md` | Every reference checkout with its licence and exactly what it covers and does not. |
| `README.md` | The status paragraph and the dashboard a newcomer reads first. |

## Checking your work

Run what the change touches; do not run the whole world every time.

```bash
cmake --build build                     # must stay warning-clean (-Wall -Wextra)
ctest --test-dir build --output-on-failure   # includes pass_commit (needs the pass commit)
scripts/pass_commit.sh <id> "<summary>"  # one commit per pass; refuses without the BOOTLOG entry
python3 tools/gameinfo.py Game/CUSA00743      # must still parse a real dump
python3 scripts/prepare.py Game/CUSA00743     # image step, writes out/
./build/src/p2boot Game/CUSA00743 --timeout 4 # boot harness; record the run in docs/BOOTLOG.md
python3 scripts/progress_image.py       # re-render docs/boot-progress.png from the JSON
```

For a change that can move the frame path, grade the run instead of reading it:

```bash
scripts/headless_probe.sh --seconds 20            # exit 1 = regression, with the reason
python3 tools/emu_debug.py out/logs/headless.log  # stop, metrics, imports answered 0
```

`docs/TOOLING.md` documents the probes, the reference-emulator comparison and their
limits on this machine.

Never weaken a test, skip it or add a suppression to make a build green. If a check cannot run
here (no dump present, no Vulkan device), say so in the report instead of claiming a pass.

## Every pass

A pass is one measured attempt to move the port forward. It is not finished — and the change may
not be reported as done — until all of this is true in the same change:

1. **Append a `docs/BOOTLOG.md` entry.** New entry at the end, dated, with the exact command,
   the exit status (a signal or fault outranks a call count), the exact stop (guest address and
   NID when there is one), the counts the run printed, and one sentence on what differs from the
   previous entry. Never edit an earlier entry's conclusion; supersede it with a new entry and
   say which one it supersedes.
2. **Update `docs/boot-progress.json`, then re-render.** For every layer the run measured, set
   the `value`, rewrite its one-line `detail` and `gap` from what was actually observed, and
   refresh `stop`, `next_measurement` and `verified`. Then run
   `python3 scripts/progress_image.py`. The script recomputes `overall` from the rows and refuses
   to write a picture that contradicts them: when it fails, fix the rows, never the guard.
   Never hand-write or retouch the PNG to make the state look further along.
   The same script writes the dashboard block in `README.md` (between the `<!-- dashboard:begin -->`
   and `<!-- dashboard:end -->` markers): the layer table, the overall figure, the gates, the stop
   and the next measurement, stamped with the sha256 of the JSON. Never edit that block by hand;
   `ctest` case `pass_commit` fails while the stamp is older than the data.
3. **Update `docs/MODULES.md`** for every export whose behaviour changed: the observed call, what
   the implementation now does, and the status (`done`, `partial`, `planned`, `unknown`).
4. **Update `docs/ROADMAP.md`** when a phase, its state or an exit criterion moved, and
   `docs/ARCHITECTURE.md` when a decision changed rather than a number.
5. **Update the `status` block in `docs/boot-progress.json`** when the one-sentence state changed:
   `headline`, `summary` and the `points` list are the README's status paragraph, and
   `scripts/progress_image.py` writes it, the layer table and the dashboard from that JSON. Never
   edit those paragraphs in `README.md`; edit the JSON and run the script.
6. **Name the next step in one line**, identically in the BOOTLOG entry and in the dashboard's
   `next_measurement`, so the next pass starts from a measured instruction instead of a guess.
7. **Record the sweep and the comparison.** Every pass runs `python3 tools/ref_search.py` across
   all checkouts and records the pattern, the hits and the `NOT COVERED` rows in a new section of
   `docs/BLOCKER-REFERENCES.md`. Every pass also states what the reference-emulator comparison did
   — `scripts/reference_probe.sh`, then `python3 tools/frame_compare.py` against `out/frames/current` — or
   why the harness cannot run here and what was compared instead. `ctest` case `pass_commit` fails
   when either record is missing, so neither step can be skipped quietly.
8. **No frame claim without a measured comparison.** An entry that says the presented frame
   carries content (any of `non-black`, `presented frame`, `carries the guest`) must also carry a
   line that starts with `frame diff:` and holds the two sides' measured figures — the port's
   frames against a reference capture, from `python3 tools/frame_compare.py out/frames/current --against
   out/ref-*/frames`. Measured colours and lit percentage on both sides, and the ratio between
   them, go on that line. "The frame has content" is not evidence that the frame is *right*: this
   rule exists because (cv) claimed the loading screen from a frame whose own comparison shows
   1,745 colours against the reference's 1,449 per-frame best and a median lit of 0.0 % against
   100.0 % (measured 2026-12-10 (cw)). `ctest` case `pass_commit` fails while the line is missing.
9. **Make the pass commit.** Run `scripts/pass_commit.sh <id> "<summary>"` after the docs above
   are written; it refuses when the newest `docs/BOOTLOG.md` entry is not `<id>`, commits the
   whole tree, and writes the message `pass <id>: <summary>`. `ctest` case `pass_commit` then
   fails if that commit is missing.

Docs that disagree are a bug. The JSON, the PNG, `BOOTLOG.md`, `ROADMAP.md` and the README status
must tell the same story, and no figure may rise without a run behind it in `BOOTLOG.md`. A run
whose numbers were never written down does not count as verified.

### Reference sweep (every pass)

Every checkout in `third_party/refs/` is consulted on every pass — all of them, not only the one the
prompt names. The checkouts are git-ignored, so a fresh clone has none: `python3 scripts/fetch_refs.py`
clones the missing ones shallow, and `tools/ref_search.py` calls it automatically before a sweep.
Before a blocker is worked:

1. Run `python3 tools/ref_search.py '<pattern>'` for it (try a second wording before concluding a gap:
   `mp3` misses shadPS4's `ajm_mp3.cpp`, `SaveDataDialog` misses Kyty's `Dialog.cpp`).
2. Record the sweep in `docs/BLOCKER-REFERENCES.md`: pattern, hits with path:line, and every
   reference that reported `NOT COVERED`. Remove nothing; a recorded miss is evidence.
3. Name the reference file and line that a change was derived from in that pass's BOOTLOG entry, and
   follow `docs/REFERENCES.md` for licence and attribution (copyleft references are read for
   behaviour; copied code keeps its notice and is recorded in `gpu/VENDOR.txt` or beside the file).

A pass that works a blocker without a recorded sweep is not finished.

## Per-pass git commit (owner's instruction, (ma))

- The repository is the safety net. **Every pass ends with exactly one commit**, made by
  `scripts/pass_commit.sh <id> "<summary>"`. The script refuses to run unless the pass entry is
  already the newest one at the end of `docs/BOOTLOG.md`, commits the whole working tree, and
  enforces the `pass <id>: <summary>` message format.
- `scripts/check_pass_commit.py` (ctest case `pass_commit`) fails when the newest BOOTLOG id has
  no commit, so the commit is part of the checklist, not an afterthought: update the docs, commit,
  then run the final `ctest`.
- Never rewrite or force-push history, and never edit or drop an old pass commit. To undo a bad
  pass, `git revert` it or start the next pass from its parent; the bad pass's entry stays in
  `BOOTLOG.md`.
- To localise a regression, `git bisect` over the pass commits with
  `scripts/headless_probe.sh` as the test command; the pass that introduced it is found without
  re-measuring by hand.
- The user's dump (`Game/`), the reference checkouts (`third_party/refs/`), the build trees and
  `out/` are ignored by `.gitignore` and are never committed.

## Repository hygiene

- Generated output goes to `build/`, `work/`, `out/` and `user/` — all ignored. `out/` holds
  frame pictures only, in the three folders `out/frames/reference`, `out/frames/current` and
  `out/frames/oldframes`; logs, dumps, the prepared image and the reference emulator build go to
  `work/`.
- One logical change per commit; the message says why, not just what.
- Do not commit editor or OS files (`.idea/`, `.vscode/` unless the project needs shared
  settings, `*.swp`, `Thumbs.db`).
