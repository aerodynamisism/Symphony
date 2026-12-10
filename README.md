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
the game makes, reads the game's assets and presents at **54.5-54.7 flips/s**, below the 60 fps
floor. The picture is not the title screen. The last measurement (bl) named the frame path's worst
submission and cut it: **181.8 of its 182.3 ms is composition on the submitting thread** (180.8 ms of
CPU), 1.5 ms per drawn quad, and the guest draws the **same full-target 1920x1080 copy dozens of
times in a row**. A repeated copy is now skipped (16,896 of 18,117 in a 24 s run) and every full-target
quad is written as rows instead of through the per-pixel loop (13 such draws left in 52,000). Three
consecutive probes read 54.6, 54.7 and 54.5 flips/s against 50.9-52.8 before the change. The median
presented frame is still black, because the guest's UI draws are absent from the stream: the app's
screen switch waits in state 1 for a field its own class only writes 0 to, and the only screen the
manager installs is the intro video. The presented frame is not yet deterministic across runs: the
same guest draw captured black in one run and 512 colours in another, so this pass claims no change
to the picture.

The dashboard below is the measured state. `docs/boot-progress.json` holds the data, and
`scripts/progress_image.py` renders `docs/boot-progress.png` from it; the renderer refuses
an overall figure that disagrees with the rows.

| Layer | Coverage | Evidence | Gap |
| --- | ---: | --- | --- |
| SELF / ELF loading | 100% | SELF container, 10 program headers, 2 PT_LOADs copied; nothing guessed. | none measured |
| Container layout | 100% | Base file = guest + 0x67f0 in `eboot.bin`; each PT_LOAD by its own SELF entry. | none measured |
| Placement + relocations | 100% | Loaded at bias `0x40000000`; 25,596 RELA applied; STT_OBJECT slots get their object. | none measured |
| Import plumbing | 99% | 352 exports, no wrong NID. | 200 imports unbound; 13 answered-0 calls across 10 NIDs (Remoteplay, Ssl, Http, NpWebApi, NpMatching2, VoiceQoS) |
| Entry contract | 100% | Params block, 8 MiB guest stack with a 64 KiB TLS pad, exit callback; the import ABI carries the guest's rsp and stack arguments. | none measured |
| HLE runtime (libc, libkernel) | 100% | 352 exports; 21.02 M calls served in a 20 s run, 13 answered 0. | HTTP, SSL, NP web API, save data, trophies |
| Syscall layer | 10% | seccomp trap armed; ENOSYS answered and logged with arguments. | 0 Orbis syscalls reached yet |
| GPU (GNM to Vulkan) | 80% | (bl) the composition executes the guest's draws; the worst submission is 182.3 ms and 181.8 ms of it is `compose_try()` on the submitting thread (180.8 ms of CPU), 1.5 ms per drawn quad, with 0.0 ms of atlas decode. A full-target quad is copied as rows, and a copy that repeats the previous one is skipped: 16,896 of 18,117 in a 24 s run, 54.5-54.7 flips/s over three consecutive probes (50.9-52.8 before), 0 unresolvable draws. | the median presented frame is still black because the guest's UI draws are absent from the stream: the app screen switch waits in state 1 for a field its own class only writes 0 to, and the only screen the manager installs is the intro video (ah); 125 distinct 8.3 MB copies still run in a heavy submission, and the presented frame is not deterministic across runs; no Vulkan draw; `gpu/` unlinked |
| Audio, input, save, profile | 84% | The pad is live and the guest polls it: `scePadOpen` -> handle 1, 855 reads in 25 s, a held Cross changes the frame; ATRAC9 163,842 frames decoded, 59.973 s of audio written in 60 s with 0 underruns; (bj) 561 pad reads in 20 s, 0 button-mask changes, last mask 0x0000. | MP3 undecoded; no physical pad pressed in a run here (a synthetic press was used); no save written, because the guest never reaches the save path |

**Overall layer coverage: 85.9%.** This figure is the mean of the rows above. It is not a
playability figure. **Gates met: 1 of 3** — the entry runs the game's own code; the present path
holds 54.5-54.7 flips/s with 0 unresolvable draws, but the median presented frame is black and the
rate is under the 60 fps floor, so that gate is not met; playing a level at 1:1 is not met. The GPU
row fell from 88% to 80% in (nl) because the coloured capture recorded in (nf) did not re-measure;
(bl) leaves it at 80% for the same reason: the median frame is still black.

**Where it stops (bl).** The port signs in, boots at 54.5-54.7 flips/s with ~54k draws in 24 s, and
the engine walks the guest's `MainWidget` every frame. The frame path's worst submission was named
and cut this pass: it is composition on the submitting thread (1.5 ms per full-target draw), and the
copy that the guest submits again and again is now skipped. What remains is 125 distinct 8.3 MB
copies in the heaviest submission. (bk) took the atlas decode off the frame path; see the next
paragraph.

**The atlas decode (bk).** The port signs in, boots at ~52 flips/s with ~50k draws, and the engine
walks the guest's `MainWidget` every frame. The guest's 4096x4096 BC3 atlas used to be decoded
inside the submission it was first sampled in; it now decodes in 171.4 ms on a worker thread, with
the same bytes (checksum `0x7cfe5bb0296a0d79`), and no submission carries that cost any more (the
longest is 180.7 ms against 245.7 ms with the decode back on the thread). The picture follows the
decode: at flip 520, 2 of 3 captured frames are coloured (1,745 colours); a capture inside the
~9 frames the decode takes is black, because a draw that samples a texture still being decoded is
refused. The median frame is still black: the app's screen switch `0x403000a0` sits in state 1,
waiting for `[switch+0x88]+0x1c == 1`, and that class writes only 0 to the field; the only screen the
manager installs is the intro video (ah). That 180.7 ms submission was named in (bl): it is the
composition, at 1.5 ms per full-target draw, and the repeated copy inside it is now skipped.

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
| System calls | 352 exports served, including libSceNet, libSceNetCtl, the libScePosix socket entries, and `libSceErrorDialog`; every remaining answered-0 call belongs to one libstdc++ destructor, HTTP, SSL, NP or the save-data and trophy groups. |
| Assets | The game opens `main.rsb` and loads its title-screen resource groups through its own threads. |
| Frame path | (bj) 52.8 flips/s, 0 unresolvable draws, 1 of 3 captured frames coloured (1,745 colours) at flip 500; the median frame is black, against the reference's 1,361 median colours and 100% lit. The stream carries 35-36 draws per command buffer, one launch state and one moving vertex cursor; 607 of 608 quads are the full target, so the picture is the atlas page. |
| GPU | The composition executes the guest's draws and samples its textures; the BC3 atlas decode is 137.9 ms per atlas (was 688.2 ms). `gpu/` is not linked into the boot path and no Vulkan draw runs. |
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
