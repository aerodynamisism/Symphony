# Roadmap

Phases are sequential. Each one has an exit criterion that can be checked, not
a feeling: a phase that "mostly works" is not finished, because the next phase
builds on it. The measured history of every attempt is in
[BOOTLOG.md](BOOTLOG.md); this file keeps the phase states, the criteria and
the current position.

State legend: **done**, **in progress**, **queued**.

## Current state

- M1 and M2 are done. M3 is in progress (80 %), M4 in progress (70 %), M5 in
  progress (10 %), M6 in progress (25 %). Source: [boot-progress.json](boot-progress.json).
- The game's own entry point runs, the runtime serves **347 exports**, the guest
  reads its asset bundle, opens its RakNet socket and presents at the 1080p60
  target rate. Measured in (mo): 59.4 flips/s over 60 s, 44.43 M calls, 5,545
  answered 0, exit 0, `ctest` 16/16.
- Broadcast (mo): the front end **does** start, and the claim that it never does is
  withdrawn. The loading model leaves state 0, the 0x198-byte screen is built at
  `ctl+0x70` and presented from flip 47 to flip 552 (about eight seconds), and
  `loaded(0x6ee)` reaches 1. A baseline build of (mn) shows the same, so the older
  record was stale when it was written, not changed by this pass.
- Current stop (ne): `0x1f88900` is not a scene target but the other half of a full-surface copy
  ping-pong with `0x1f9bf80`; the atlas layer writes colour and the copies then restore a stale surface.
  The route decision is one function, `p2_compose_route`, pinned by a ctest case on the chain itself.
- Next measurement (ne): read the present-chain ring trace, which names the last writes to
  `0x1f9bf80`, `0x1f88900` and `0x1fc7680` before each present copy, and fix that write order or aliasing.
  The Vulkan route (`gpu/`) remains the future 60 fps path.
  The Vulkan route (`gpu/`) remains the future 60 fps path.
  The Vulkan route (`gpu/`) remains the future 60 fps path.
  an empty page, so the address form is the next thing to settle.
  The Vulkan route (`gpu/`) remains the future 60 fps path.
  atlas dump, so the black is located in the guest's own upload rather than in this port.
  The Vulkan route (`gpu/`) remains the future 60 fps path.
  passes black through the vertex attribute, so that constant is the only remaining source of colour.
  The Vulkan route (`gpu/`) remains the future 60 fps path.
  The Vulkan route (`gpu/`) remains the future 60 fps path and the way to recover the fill's cost.
  path and the way to recover the fill's cost.
  route (`gpu/`) remains the future 60 fps path and the way to recover the fill's cost.
  (`gpu/`) remains the future 60 fps path and the way to recover the fill's cost.
  passes; the reference field is (204,0,1), i.e. `3f4ccccd` in the constant. The Vulkan
  route (`gpu/`) remains the future 60 fps path and the way to recover the fill's cost.
- GPU composition executes (jc), but no Vulkan draw exists and `gpu/` is not
  linked into `p2boot`, so every frame comes from the runtime's software stages.

## M0 — Scaffold — done

Layout, build, docs, dump inspection, image preparation, loader, unit tests.

Exit (met): `cmake --build build` and `ctest` are green; `p2probe CUSA00743`
reports a usable dump; `scripts/prepare.py` writes `out/game_image.bin` and
records the `image_base` that [GAME_FILES.md](GAME_FILES.md) documents.

## M1 — Boot to the entry point — done

Map the image, install a module table and jump. The first objective is not a
frame: it is reaching the game's own `main` and naming the first import it
cannot resolve.

Exit (met): the entry runs its constructor chain and calls `main` at guest
`0x19b100`; a stop inside guest code is reported with its address and, when
there is one, its import NID. Evidence: [BOOTLOG.md](BOOTLOG.md).

Landed: container layout from the SELF entry table (`image_base = 0x67f0`),
biased load with all 25,596 relocations applied, import stubs and GOT slots
routed to a dispatcher that names them by library and NID, the reference entry
contract (params block, exit callback, 8 MiB guest stack, FS = guest TCB), the
seccomp syscall trap and guest-address fault reporting.

## M2 — Runtime spine — done (ay)

`libc`, `libSceFios2` serving `/app0`, `libScePosix`, `libSceRtc`,
`libSceUserService`, `libSceSystemService`, `libSceSysmodule`, threads and
synchronisation.

Exit (met): the game opens and reads `/app0/game_data/main.rsb` end to end,
loads its resource groups with its own decompression threads, and reaches the
display setup. The "blocks in `libSceVideoOut`" clause of the original
criterion was superseded when the display came up in (x).

State: 342 exports implemented, 6 calls answered 0, all of them HTTP, SSL, NP or
platform entry points that belong to M5/M6 ([MODULES.md](MODULES.md)). The
runtime is plain C; the only C++ translation unit is the guest exception
forwarder.

## M3 — GPU: first frame — in progress (80)

`gpu/`: command processor, GCN decode, shader translation, textures, presenter,
plus `libSceVideoOut`, `libSceGnm`, `libSceGnmDriver`, `libSceGpuAddress` and
`libSceShaderBinary`.

Exit (not met): the PopCap logo animation renders at a stable frame rate with no
Vulkan validation errors, and a frame capture shows the expected geometry. The
phase must also hold the project floor: **60 fps at 1080p** on the floor
hardware (Vulkan 1.2, 6 GB VRAM, 5 GB RAM), with **every shader compiled before
the loading screen ends** and no presented frame creating a pipeline.

State: the runtime decodes the guest's command buffers and presents the buffer
the guest names. A frame is now read from the stream: solid fills into
`0x01f9bf80`, 38 textured draws into `0x01f88900`, one present copy into the flip
buffer. The guest's constants and transform are correct (scale 1/960 and 1/540,
translation -1/1, 4/4 vertices inside the view volume), and with the software
raster engaged the fill layer reaches the flip buffer (2 of 4 captured frames
coloured, 32 levels, 24.8% lit). The gap is the executor for the 38 textured
draws: they sample a full-size surface, so the copy stage takes them for
whole-surface copies, and there is no per-quad path (quad rect, UV rect, vertex
tint, blend). No Vulkan draw runs and `gpu/` is not linked into `p2boot`.
Texture upload is the measured gap: the
direct-memory pool holds 4 of 512,000 non-zero pages (jc).

## M4 — Input and audio — in progress (70)

`libSceAudioOut`, `libSceAjm` (ATRAC9), `libScePad` over the host keyboard and
gamepads, menus and one level playable end to end.

Exit (not met): start a game from the menu, finish a level, with sound and a
gamepad.

State: audio is real. The guest's ATRAC9 payloads decode (163,842 frames in a
150 s gated run, (er)), and the mixed output reaches an opened ALSA device with
0 underruns and a clean drain (lb). `libScePad` implements all eight imported
exports with the `OrbisPadData` layout pinned by a unit test
([MODULES.md](MODULES.md)). The criterion stays open because the guest never
calls `scePadOpen`: it stops in the front end before a menu exists, and input
latency cannot be measured until a real pad read is on the frame path.

## M5 — Saves, dialogs, content — in progress (10)

`libSceSaveData` and the save-data dialog writing PS4-format saves,
`libSceAppContent` for the five add-ons in `Game/DLC/`, the launcher (game folder,
settings, controllers) and the `user/` layout.

Exit (not met): progress survives a restart, and an add-on's content is visible
in the game.

State: `libSceAppContent` is real (ks). It answers the SKU flag, reads
`USER_DEFINED_PARAM_1..4` from the application's `sce_sys/param.sfo`, and
enumerates `<parent of the game folder>/DLC/<title id>/<label>/sce_sys/param.sfo`
with the reference's count-query and `hit_num` semantics: five entries in this
dump, each reported Installed. The common and save-data dialogs are modelled as
polled state machines (ko). `libSceSaveData` itself, the dialog's file side, the
launcher and the `user/` layout are planned.

## M6 — Network, trophies, packaging — in progress (25)

`libSceNpTrophy`, `libSceNet` and `libSceNetCtl` for RakNet, graceful failure for
`libSceNp*`, packaging (AppImage and folder zip) and a performance pass.

Exit (not met): a build a new user can install and play without reading this
repository.

State: the socket layer is real (mn). `libSceNet`'s sixteen imports and the ten
`libScePosix` socket entries are served against host sockets, with the guest's
descriptor table shared by files and sockets, and `libSceNetCtlGetInfo` reads this
machine's link state. The engine's RakNet socket is created, configured and bound;
the receive loop has not started yet. `libSceNpTrophy` and packaging are not
started, and the 6 calls still answered 0 (Remoteplay, Ssl, Http, NpWebApi,
NpMatching2, VoiceQoS) are this phase's next work.

## Non-goals

- macOS and ARM64 (that is PS4Recomp's problem), and therefore an
  x86-64 to ARM64 translator of this project's own.
- Upscaling (FSR, DLSS), frame generation, HDR and ultrawide: a 2D title gains
  little and the support surface grows a lot.
- A general PS4 emulator. If Peggle 2 does not call a module, it is out of
  scope, however tempting a generic implementation looks.
- A modding API. Loose-file overrides may come later; a plugin SDK will not.
