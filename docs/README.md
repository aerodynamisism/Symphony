# Documentation

Symphony (Peggle 2 Ps4 Recomp). Start here. Each file is the spec for one part of the port; if code and a note
disagree, the note is stale and gets fixed in the same change.

## Current position

M2 (the runtime spine) is done: the game's own entry point runs, the HLE serves
every libc/libkernel call the measured runs make (216 exports, 16 answered-0
calls left, all M5/M6 scope), and the guest reads `main.rsb` end to end,
decompressing seven group loads with its own threads. The boot stops at guest
`0x82af4a`, a NULL read in the game's own record walk during group
decompression — the renderer's (M3's) entry point. Evidence:
[BOOTLOG.md](BOOTLOG.md), (ay).

The measured picture of that state is [boot-progress.png](boot-progress.png), a
dashboard rendered from [boot-progress.json](boot-progress.json) by
`scripts/progress_image.py`. The JSON is the data (one value, one line of
evidence and one gap per layer); the PNG is never edited by hand. The renderer
refuses to draw an overall figure that disagrees with the layer rows, so the
picture and the table cannot drift apart.

| File | Answers |
| --- | --- |
| [ARCHITECTURE.md](ARCHITECTURE.md) | What the components are, how a frame gets to the screen, why this model and not a recompiler. |
| [GAME_FILES.md](GAME_FILES.md) | What is actually inside `CUSA00743/` — measured, with the numbers. |
| [MODULES.md](MODULES.md) | The 37 PS4 libraries the executable names, what each must do, priority. |
| [GRAPHICS.md](GRAPHICS.md) | GCN/PM4 → Vulkan: what to translate, what to vendor, what Peggle 2 needs. |
| [MEMORY.md](MEMORY.md) | Guest address space, the identity mapping, GPU-visible memory, readbacks. |
| [PATCHES.md](PATCHES.md) | The patch file format, how patches are applied, what may be shipped. |
| [ENVIRONMENT.md](ENVIRONMENT.md) | `P2_*` variables, status of each. |
| [BOOTLOG.md](BOOTLOG.md) | What each `p2boot` run actually did, measured. |
| [ROADMAP.md](ROADMAP.md) | Phases M0–M6 with exit criteria. |
| [REFERENCES.md](REFERENCES.md) | Upstream projects and exactly what is taken from each. |
| [LEGAL.md](LEGAL.md) | What is not distributed, and the licence position. |
| [boot-progress.json](boot-progress.json) | Per-layer coverage and evidence; the phase states. |
| [boot-progress.png](boot-progress.png) | The dashboard, rendered from that JSON. |

Status legend used in these notes: **done**, **partial**, **planned**, **unknown**
(observed but not understood).

After every measured run, these files move together: `BOOTLOG.md` gets a new entry,
`boot-progress.json` is updated and the PNG re-rendered, and `MODULES.md`, `ROADMAP.md`
and the README status follow when their subject changed. The full procedure is in
[AGENTS.md](../AGENTS.md), "Every pass".
