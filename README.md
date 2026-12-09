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
the game makes, reads the game's assets and presents the game's own art at about 50 flips/s,
close to the 60 fps floor. The flip buffer now carries the guest's own art — the Peggle 2
logo, the rainbow, the clouds — decoded from the guest's own BC3 texture with the PS4 tile
order. The picture is not the title screen yet: the draws the guest submits into its composite
are full-target blits of the whole atlas (UV `0..1`, no per-sprite rectangle in the vertex
data, the 58 context registers, the uconfig registers, the V# descriptors or the pixel
program), so the composite shows the atlas page, and the background fill is black.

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
| GPU (GNM to Vulkan) | 88% | The presented draws execute and carry the guest's own colour: 4 of 4 captured frames coloured, 1,745 colours, 51.7% lit, 50.1 flips/s. The PS4 BC3 tile order (8x8-block Morton) is pinned by ctest. The guest's per-draw viewport is read from `PA_CL_VPORT_*` (`0x10F..0x112`) since (nk). | the composite is the full atlas page because the guest's own draws are full-target atlas blits; background fill black; no Vulkan draw; `gpu/` unlinked |
| Audio, input, save, profile | 82% | NP state callback and 5 add-ons; dialogs; ATRAC9 163,842 frames decoded. | MP3 undecoded; `scePadOpen` never called |

**Overall layer coverage: 86.6%.** This figure is the mean of the rows above. It is not a
playability figure. **Gates met: 1 of 3** — the entry runs the game's own code; the present
path is healthy at the required rate; playing a level at 1:1 is not met.

**Where it stops.** (nf) The presented frame is the guest's own art at last. Three faults stood between the
composite and the flip buffer, and each was measured: the compose time budget was refusing every draw whose
target is a registered flip buffer (199,923 of 200,000 draws skipped, 0 writes into the flip buffers); the
10-format sampler re-decoded the whole 8.3 MB source surface for every copy (9.3 flips/s); and the offscreen
write path took its row stride from the source's width, so a 4096-wide atlas drew diagonal bands into the
1920-wide composite. The atlas itself was decoded with the wrong tile order: the PS4 layout is a row-major grid
of 8x8-block tiles in Morton order, and with that walk the guest's 16 MB atlas decodes to the title screen's own
art. What is left is placement: each sprite is drawn at its atlas position instead of its screen position, the
background fill is black, and a white region covers the lower right.

**Input works (ni).** The guest opens the pad and polls it 855 times in 25 s, and a held Cross reaches it and
changes the frame in 1,159,592 of 2,073,600 pixels. The overlay draws are batched strips (6 and 12 vertices);
drawing all of their quads made the picture worse, so the port still draws one quad per draw.

**Scissor and fans (nj).** The compositor now clips each draw to the guest's own scissor rectangle
(`PA_SC_GENERIC_SCISSOR_TL/BR`, `0x190`/`0x191`), which it did not apply at all before. The overlay draws are
triangle fans of 6 and 12 vertices; with the scissor applied, drawing the whole fan and drawing its first
four vertices give the same picture (1,745 colours, 51.7% lit), and the whole fan costs 44.1 flips/s against
50.1, so the clamp stays.

**Next measurement.** (nj) Print the four vertex colours and the pixel program's output mask for one
full-target fan that samples the atlas at UV 0..1.

**Placement, measured.** (ng, nh) The placement question is now measured from three sides. Every atlas draw the
port executes is a full-screen quad in the guest's *own* vertex data (`(0,0)` to `(1920,1080)`, UV `0..1`); the
viewport registers read 0 at those draws; the pixel program's user data holds no rectangle; and the vertex
program's only constant is the projection (`1/960`, `-1/540`, translate `-1, 1`), which it loads with
`S_BUFFER_LOAD_DWORDX4` and multiplies the position by. Over 40 s the quad rectangles are 70 at `(0,0)-(1,1)`,
47 at `(0,0)-(1920,1080)` and 1 at `(0,0)-(14400,4556)`, and the composite draws are full-surface copies. So the
port draws what the guest submitted: the atlas page itself, full-target. The next measurement is the vertex
*fetch* — the attribute table's per-attribute offset, stride and format for a unit-quad draw.

The audio path was measured in the same pass: a 60 s ALSA run wrote 59.973 s of audio in 2,836 writes with 0
recovered errors and 0 failed writes, and a WAV capture of the guest's stream has no gap after its 21.4 s lead-in.
The choppiness heard on the host is therefore not an underrun and not a gap in the guest's stream.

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
ctest --test-dir build --output-on-failure   # 17 cases, including the pass-commit check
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
| Frame path | The flip buffer is presented near 50 flips/s and carries the guest's own art: 4 of 4 captured frames coloured, 1,745 colours, 51.7% lit, against the reference's 1,361 median colours and 100% lit. |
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
