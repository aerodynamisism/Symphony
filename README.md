# Symphony — Peggle 2 for PC

![Symphony wordmark: bubble letters in red, white and blue, with a glossy blue sphere as the O](symphonybranding.png)

Symphony runs *Peggle 2* for PlayStation 4 (`CUSA00743`, app version 01.00) as a native
program on a Linux or Windows x86-64 PC. The PS4 uses the same x86-64 instruction set as a
PC, so the game's own code runs unchanged. The port supplies the two layers a PC does not
have: the PS4 operating system, reimplemented as a small C runtime, and the PS4 GPU,
translated to Vulkan.

This repository holds the runtime, the GPU translation layer, the tooling and the design
notes. It contains no game code, no Sony code and no game assets. You need your own
decrypted dump.

## Status

**Not playable yet.** Symphony boots the game's own entry point, serves the system calls
the game makes, reads the game's assets and presents at about 50 flips/s, close to the 60 fps
floor. The picture is not the title screen. The last measurement (nl) traced 600 draws of one
front-end frame: 568 of them are 6-vertex textured draws sampling the guest's own 4096 BC3
atlases and 32 are copies, and **every one of the 600 resolves to the same position buffer and
the same full-target quad** `(0,0)-(1920,1080)` with UV `0..1`. The VS user data, the kappa V#
and its matrix are identical for all 341 sprite draws of the frame; only target, texture and
index count differ. So the per-sprite rectangle is not in any per-draw state the port reads:
the guest rewrites one shared staging buffer as it builds the frame, and the port reads those
bytes after the fact. In that state no composited frame reaches the flip buffer on this host
today: 0 of 1,475 flips were written out at 50.0 flips/s.

The dashboard below is the measured state. `docs/boot-progress.json` holds the data, and
`scripts/progress_image.py` renders `docs/boot-progress.png` from it; the renderer refuses
an overall figure that disagrees with the rows.

| Layer | Coverage | Evidence | Gap |
| --- | ---: | --- | --- |
| SELF / ELF loading | 100% | SELF container, 10 program headers, 2 PT_LOADs copied; nothing guessed. | none measured |
| Container layout | 100% | Base file = guest + 0x67f0 in `eboot.bin`; each PT_LOAD by its own SELF entry. | none measured |
| Placement + relocations | 100% | Loaded at bias `0x40000000`; 25,596 RELA applied; STT_OBJECT slots get their object. | none measured |
| Import plumbing | 99% | 347 exports, no wrong NID. | 200 imports unbound; 6 answered-0 calls (Remoteplay, Ssl, Http, NpWebApi, NpMatching2, VoiceQoS) |
| Entry contract | 100% | Params block, 8 MiB guest stack with a 64 KiB TLS pad, exit callback; the import ABI carries the guest's rsp and stack arguments. | none measured |
| HLE runtime (libc, libkernel) | 100% | 347 exports; 22.67 M calls served, 6 answered 0. | HTTP, SSL, NP web API, save data, trophies |
| Syscall layer | 10% | seccomp trap armed; ENOSYS answered and logged with arguments. | 0 Orbis syscalls reached yet |
| GPU (GNM to Vulkan) | 80% | The composition executes the guest's draws, samples its textures and reaches a flip buffer with `P2_GPU_COMPOSE_OFFSCREEN=1`: 6 of 6 captured frames coloured, 1,745 colours, 51.7% lit, 49.1 flips/s, and the frame shows the game's own logo, rainbow, sun and clouds. Every traced draw is one full-target quad with UV `0..1`. | the sprite rectangle is not in the vertex data (consecutive draws are byte-identical in every shader and uconfig word) and the guest's pixel program does not run yet, so nothing maps the atlas to the screen; on the default path no composed frame reaches a flip; no Vulkan draw; `gpu/` unlinked |
| Audio, input, save, profile | 84% | The pad is live and the guest polls it: `scePadOpen` -> handle 1, 855 reads in 25 s, a held Cross changes the frame; ATRAC9 163,842 frames decoded, 59.973 s of audio written in 60 s with 0 underruns. | MP3 undecoded; no physical pad pressed in a run here (a synthetic press was used) |

**Overall layer coverage: 85.9%.** This figure is the mean of the rows above. It is not a
playability figure. **Gates met: 1 of 3** — the entry runs the game's own code; the present path
runs at the required rate (50.0 flips/s, 0 unresolvable) but composes no frame in the current
state, so that gate is not met; playing a level at 1:1 is not met. The GPU row fell from 88% to
80% in (nl) because the coloured capture recorded in (nf) did not re-measure.

**Where it stops (oo).** The composite reaches a flip buffer: with `P2_GPU_COMPOSE_OFFSCREEN=1` the port
writes 6 of 6 captured frames, 1,745 colours, 51.7% lit at 49.1 flips/s, and the frame shows the game's own
logo, rainbow, sun and clouds, sitting at their positions inside the 4096x4096 atlas. The raw command stream
now says why. In one dumped command buffer of 34 draws, everything - target, texture, descriptor table,
kappa, every shader and uconfig word - is written **once per submission**, and the only thing that moves
between draws is context register `0x102`, a vertex cursor that steps by 6, the draw's own vertex count. So
the draws are not identical after all; they are one launch state with a moving vertex cursor. But the buffer
that cursor indexes holds no sprite: over 700 records (22 KB) the x values are 0, 1920, 281, 750, 1468 and
1828, and every group of six is either the full-target quad or a quad **zero pixels wide**. Pointing the
fetch at the cursor measured 185 colours and 1.4% lit instead of 1,745 and 51.7%, so that reading is wrong
and was reverted.

**Input and audio stand (ni, nj).** The guest opens the pad, polls it 855 times in 25 s, and a held Cross reaches
it and changes the frame in 1,159,592 of 2,073,600 pixels; the compositor clips each draw to the guest's own
scissor rectangle. A 60 s ALSA run wrote 59.973 s of audio in 2,836 writes with 0 underruns, and a WAV capture of
the guest's stream has no gap after its 21.4 s lead-in, so the choppiness heard on the host is neither.

**Next measurement.** Decode the pixel program of the draw that composes `0x1f88900` and read every
`S_LOAD_DWORDX4` source, to name where its atlas-to-screen rectangle comes from: the stream gives that draw
no per-draw constant except the vertex cursor.

The full run-by-run record is in [docs/BOOTLOG.md](docs/BOOTLOG.md).

## Requirements

- A Linux or Windows x86-64 PC with a Vulkan 1.2 GPU, 6 GB of VRAM and 5 GB of system RAM,
  at 1080p60. The GTX 1080 Ti and the Steam Deck are the reference machines.
- CMake 3.20 or newer, Ninja, a C11 and C++20 compiler, and Python 3.10 or newer.
- Vulkan headers. They are optional for the scaffold build and required for `gpu/`.
- Pillow, for the dashboard script only (`scripts/progress_image.py`). The build, the tests
  and every other script need the Python standard library alone.
- Your own decrypted copy of *Peggle 2* for PS4 (`CUSA00743`), at `Game/CUSA00743/`. The tools
  read it; the repository never contains it.

## Build

```bash
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build --output-on-failure   # 18 cases, including the pass-commit check
```

## Run

Put your dump at `Game/CUSA00743/` and your add-ons at `Game/DLC/CUSA00743/`, then:

```bash
python3 tools/gameinfo.py Game/CUSA00743          # inspect the dump
python3 scripts/prepare.py Game/CUSA00743         # write out/game_image.bin and out/image.json
./build/src/p2probe Game/CUSA00743                # check the dump end to end
./build/src/p2boot Game/CUSA00743 --timeout 20    # map the image and run the game's code
```

`p2boot` prints what it measured: the stop, the export census, the calls it served, and the
flip rate. Use `--timeout 20` or longer for a frame measurement; the guest presents nothing
before 10 seconds.

## Checks

```bash
scripts/headless_probe.sh --seconds 20            # grade a run; exit 1 on a regression
python3 tools/emu_debug.py out/logs/headless.log  # read the stop and the metrics
python3 scripts/progress_image.py                 # re-render the dashboard from the JSON
```

`docs/TOOLING.md` documents every probe, and `docs/ENVIRONMENT.md` lists the `P2_*`
diagnostic variables.

## What works, and what does not

| Area | State |
| --- | --- |
| Loading and relocations | The game's image loads at its link addresses with all 25,596 relocations applied. |
| System calls | 347 exports served, including libSceNet, libSceNetCtl, the libScePosix socket entries, and `libSceErrorDialog`; every remaining answered-0 call belongs to one libstdc++ destructor, HTTP, SSL, NP or the save-data and trophy groups. |
| Assets | The game opens `main.rsb` and loads its title-screen resource groups through its own threads. |
| Frame path | With `P2_GPU_COMPOSE_OFFSCREEN=1` the port composes and presents: 6 of 6 frames coloured, 1,745 colours, 51.7% lit at 49.1 flips/s, against the reference's 1,361 median colours and 100% lit. The picture is the atlas page: the stream's per-draw variation is one vertex cursor, and the records it selects hold no sprite rectangle. |
| GPU | The composition executes the guest's draws and samples its textures, but `gpu/` is not linked into the boot path and no Vulkan draw runs. |
| Audio | ATRAC9 decodes and reaches an ALSA device; MP3 is not decoded. |
| Input, save, profile | Dialogs and the user service are modelled; the game never opens a pad. |

## Progress

![Boot progress dashboard: overall layer coverage, the gates, the measured stop and the next measurement](docs/boot-progress.png)

The dashboard is rendered from [docs/boot-progress.json](docs/boot-progress.json) by
`scripts/progress_image.py`. The JSON is the data: one value, one line of evidence and one gap
per layer. The script recomputes the overall figure from the rows and refuses to draw when they
disagree, so the picture cannot drift from the numbers.

## Layout

```text
├── src/                  # the port itself
│   ├── main.c            #   p2probe: load and check a game folder
│   ├── loader/           #   SELF wrapper and ELF64 program headers
│   └── runtime/          #   HLE runtime: files (/app0), memory, threads, modules
├── gpu/                  # GCN -> Vulkan: command processor, shader translator, renderer
├── scripts/              # offline steps: image preparation, probes, dashboard
├── tools/                # read-only inspection and debugging helpers (Python)
├── patches/              # shadPS4-format XML patches for CUSA00743
├── docs/                 # design notes; start at docs/README.md
├── tests/                # unit tests (ctest)
└── third_party/          # vendored code, see docs/REFERENCES.md
```

## Documentation

[docs/README.md](docs/README.md) indexes every note. Start with:

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) — components, data flow, and the decisions
  behind them.
- [docs/GAME_FILES.md](docs/GAME_FILES.md) — what is inside `Game/CUSA00743/`, measured.
- [docs/MODULES.md](docs/MODULES.md) — each PS4 library the executable names, and its status.
- [docs/ROADMAP.md](docs/ROADMAP.md) — phases M0–M6 with exit criteria.
- [docs/BOOTLOG.md](docs/BOOTLOG.md) — what each run did, with numbers.
- [docs/boot-progress.png](docs/boot-progress.png) — the dashboard, rendered from the JSON.

## How the work is done

- **One measured call at a time.** A library function is implemented when a call to it is
  observed, and its evidence is recorded. `docs/MODULES.md` marks anything else `unknown`.
- **Copy, don't rewrite.** When a reference checkout in `third_party/refs/` already
  implements a behaviour, its code is vendored with its licence and the local changes are
  recorded.
- **Docs are the spec.** A design note that no longer matches the code is a bug and is fixed
  in the same change.
- **One commit per pass.** `scripts/pass_commit.sh <id> "<summary>"` writes the commit after
  the pass entry in `docs/BOOTLOG.md`; `ctest` case `pass_commit` fails when the newest pass
  has no commit.

[AGENTS.md](AGENTS.md) holds the full rules: the pass checklist, the reference sweep, the
performance floor and the commit routine.

## Legal

Bring your own dump. This repository contains no Sony code, keys or firmware, no PopCap
assets, no `eboot.bin` and no `main.rsb`. "PlayStation", "PS4" and "Orbis OS" are trademarks
of Sony Interactive Entertainment Inc.; Peggle is a trademark of PopCap Games / Electronic
Arts. This is an independent interoperability project and is not affiliated with,
endorsed by or sponsored by any of them.

Symphony is licensed under the **GNU General Public License v2.0**; the full text is in
[LICENSE](LICENSE). The licence follows from the GPL-2.0 projects the design derives from.
[docs/LEGAL.md](docs/LEGAL.md) records the position, the vendored trees and the reporting
procedure.

## Credits

The runtime model comes from [bbport](https://github.com/deadinside28/bloodborne_pc); the
offline preparation model, tooling conventions and patch format come from
[PS4Recomp](https://github.com/wie-project/PS4Recomp); `gpu/` is planned as a derivative of
[shadPS4](https://github.com/shadps4-emu/shadPS4)'s video core. The ATRAC9 decoder is the
vendored [LibAtrac9](https://github.com/Thealexbarney/LibAtrac9) (MIT). Attribution for every
reference is in [docs/REFERENCES.md](docs/REFERENCES.md).
