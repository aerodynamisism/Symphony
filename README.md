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
the game makes, reads the game's assets and presents a flip buffer at about 58 flips/s,
close to the 60 fps floor. The
front end then stops in its own code before it builds the title screen, so the presented
picture is the game's own black loading frame. The stall is measured, not guessed: the
front end's screen router holds its eight records, its per-frame sync runs and advances the
screen id, but the sync never reaches its show call, so no screen is ever shown.

The dashboard below is the measured state. `docs/boot-progress.json` holds the data, and
`scripts/progress_image.py` renders `docs/boot-progress.png` from it; the renderer refuses
an overall figure that disagrees with the rows.

| Layer | Coverage | Evidence | Gap |
| --- | ---: | --- | --- |
| SELF / ELF loading | 100% | SELF container, 10 program headers, 2 PT_LOADs copied; nothing guessed. | none measured |
| Container layout | 100% | Base file = guest + 0x67f0 in `eboot.bin`; each PT_LOAD by its own SELF entry. | none measured |
| Placement + relocations | 100% | Loaded at bias `0x40000000`; 25,596 RELA applied; STT_OBJECT slots get their object. | none measured |
| Import plumbing | 99% | 347 exports, no wrong NID. | 200 imports unbound; 5,545 answered-0 calls, 5,532 of them `_ZNSt8ios_baseD2Ev` and 13 single calls |
| Entry contract | 100% | Params block, 8 MiB guest stack with a 64 KiB TLS pad, exit callback; the import ABI carries the guest's rsp and stack arguments. | none measured |
| HLE runtime (libc, libkernel) | 100% | 347 exports; 44.43 M calls served, 5,545 answered 0 (96% one C++ destructor). | libstdc++ `~ios_base`, HTTP, SSL, NP web API, save data, trophies |
| Syscall layer | 10% | seccomp trap armed; ENOSYS answered and logged with arguments. | 0 Orbis syscalls reached yet |
| GPU (GNM to Vulkan) | 80% | The guest does render into `0x01f88900` (49,371 of 100,000 draws). A write registry now lets the copy into it run even though the guest's clear is `(0,0,0)`, so the chain executes end to end. Default 60 s at 49.5 flips/s. | every draw in the window carries vertex colour `0xff800000` (`0,0,0,3`), and the pixel shader's own colour constant is not evaluated, so the picture is black; no Vulkan draw; `gpu/` unlinked |
| Audio, input, save, profile | 82% | NP state callback and 5 add-ons; dialogs; ATRAC9 163,842 frames decoded. | MP3 undecoded; `scePadOpen` never called |

**Overall layer coverage: 85.7%.** This figure is the mean of the rows above. It is not a
playability figure. **Gates met: 1 of 3** — the entry runs the game's own code; the present
path is healthy at the required rate; playing a level at 1:1 is not met.

**Where it stops.** (mm) Two chains are now measured separately. The front end never starts: the loading
model at `[ctl+0x68]` stays in state 0, its owner's virtual calls never happen, and the four type-0x17 senders are
never entered. The presentation chain works as far as it goes: there is no JIT to mis-resolve a virtual call
(the router's own indirect call hits), draw 8 routes to the presented buffer 0 and `tools/gpu_targets.py`
agrees. The guest submits about 19 draws per frame into surfaces of its own, but the default path
only composes copies and executes none of them, so it can present only the clear. With the software
raster engaged the guest's own draws do reach the frame: 2 of 4 captured frames are coloured, 32
levels, 24.8% lit. The title screen is still not drawn: the geometry lands in one quadrant because
the guest's constant buffers are never fetched.

**Next measurement.** Watch the loading subsystem's dispatcher `0x40337020` with `P2_CODE_COUNT` over a 60 s
run; if it fires, follow its caller, if not, read `[app+0x50]`'s update path for the missing call.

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
ctest --test-dir build --output-on-failure   # 14 cases, including the pass-commit check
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
| Frame path | The flip buffer is presented at about 49.5 flips/s. The whole chain - fill, copy into `0x01f88900`, present - now executes with the guest's own geometry and colours. It is still black because the guest asks for black here: the capture is 0 of 4 coloured against the reference's 159. |
| GPU | The composition is measured, but `gpu/` is not linked into the boot path and no Vulkan draw runs. |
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
