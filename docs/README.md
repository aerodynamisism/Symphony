# Documentation

Symphony (Peggle 2 for PC). This folder is the written specification of the port. Each file
answers one question. When code and a note disagree, the note is stale and is fixed in the
same change.

## Current state

The game's own entry point runs, the HLE runtime serves every libc/libkernel call the
measured runs make (314 exports, 24 answered 0, all network or platform initialisers), the
guest reads `main.rsb` and loads its title-screen resource groups, and the flip buffer is
presented at about 58 flips/s. The port is **not playable**: the front end stops in its own
code before it builds the title screen, so the picture is the game's own black loading frame.
The root field is `[gate+0x80]`: its pending hold keeps the controller at state 0
(`docs/BOOTLOG.md` (lz)).

The measured picture is [boot-progress.png](boot-progress.png), rendered from
[boot-progress.json](boot-progress.json) by `scripts/progress_image.py` with Pillow and a
system TrueType face. The JSON is the data: one value, one line of evidence and one gap per
layer, plus the project card and the phase states. The renderer refuses an overall figure that
disagrees with the rows, and the PNG is never edited by hand. The same run writes the dashboard
block in the root `README.md` (layer table, overall figure, gates, stop and next measurement),
stamped with the sha256 of the JSON, so the page cannot show an older state than the picture.
That block holds the root README's status paragraph too, built from the JSON's `status` block
(`headline`, `summary`, `points`), so the opening sentence is data and never a hand edit.

## Index

| File | Answers |
| --- | --- |
| [ARCHITECTURE.md](ARCHITECTURE.md) | What the components are, how a frame gets to the screen, and why the port runs the code instead of translating it. |
| [GAME_FILES.md](GAME_FILES.md) | What is inside `Game/CUSA00743/`, measured, with the numbers. |
| [MODULES.md](MODULES.md) | Each PS4 library the executable names, what its exports must do, and the status of each. |
| [GRAPHICS.md](GRAPHICS.md) | How GCN and PM4 translate to Vulkan, and what this game's draws need. |
| [MEMORY.md](MEMORY.md) | Guest address space, the identity mapping, GPU-visible memory and readbacks. |
| [PATCHES.md](PATCHES.md) | The patch file format, how patches are applied, and what may be shipped. |
| [ENVIRONMENT.md](ENVIRONMENT.md) | Every `P2_*` variable and its status. |
| [TOOLING.md](TOOLING.md) | The probes, the reference-emulator comparison and their limits. |
| [BOOTLOG.md](BOOTLOG.md) | What each run did: the command, the exit status, the stop and the counts. |
| [ROADMAP.md](ROADMAP.md) | Phases M0–M6 with exit criteria. |
| [BLOCKER-REFERENCES.md](BLOCKER-REFERENCES.md) | For each blocker, which reference checkout covers it, and the recorded sweeps. |
| [REFERENCES.md](REFERENCES.md) | Every reference project, its licence, and exactly what is taken from it. |
| [LEGAL.md](LEGAL.md) | What is not distributed, and the licence position. |
| [boot-progress.json](boot-progress.json) | Per-layer coverage and evidence, with the phase states. |
| [boot-progress.png](boot-progress.png) | The dashboard, rendered from that JSON. |

Status legend used in these notes: **done**, **partial**, **planned**, **unknown** (observed
but not understood).

## How these files move

A pass is one measured attempt to move the port forward. Every pass updates the same set of
files in one change:

1. `BOOTLOG.md` gets a new entry at the end: the command, the exit status, the stop, the
   counts and one sentence on what differs.
2. `boot-progress.json` is updated for the layers the run measured, then
   `python3 scripts/progress_image.py` re-renders the PNG and rewrites the generated dashboard
   block in `README.md`.
3. `MODULES.md` follows every export whose behaviour changed; `ROADMAP.md` follows a phase
   state or exit criterion; `ARCHITECTURE.md` follows a decision.
4. `README.md` follows the one-sentence state.
5. The next step is named in one line, identically in the BOOTLOG entry and in the
   dashboard's `next_measurement`.

The full procedure, including the reference sweep every pass records in
[BLOCKER-REFERENCES.md](BLOCKER-REFERENCES.md), is in [AGENTS.md](../AGENTS.md).
