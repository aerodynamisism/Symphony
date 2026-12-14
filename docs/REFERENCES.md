# References

What this project takes from where. Keep it accurate: a claim of authorship
where code came from an upstream project is a licence problem, not a style one.

## Primary upstreams

| Project | Licence | What is taken |
| --- | --- | --- |
| [wie-project/PS4Recomp](https://github.com/wie-project/PS4Recomp) | GPL-2.0 | The offline-preparation model (`analyze` → `build` → run), the package split between analyzer/disassembler/loader/emitter/runtime, shadPS4-format patch application at build time, the `docs/` convention of one measured note per subsystem, HLE module layout, and the environment-variable discipline (`PS4_*` there, `P2_*` here). Its AMD64→ARM64 lifter is **not** used: this target is x86-64. |
| [deadinside28/bloodborne_pc](https://github.com/deadinside28/bloodborne_pc) (bbport) | GPL-2.0 | The whole run-time model: eboot flattened offline into a memory image, a small C HLE runtime that implements only the exports the game calls, guest memory used in place by the GPU, GCN→Vulkan translation, the launcher shape, `user/` state layout, and the environment-variable style (`BB_*` there, `P2_*` here). No game-specific code is reused. |
| [shadPS4](https://github.com/shadps4-emu/shadPS4) | GPL-2.0 | HLE module behaviour and, through bbport, the video core that `gpu/` will be built from. Referenced, not yet vendored (`gpu/VENDOR.txt`). |

## Local reference checkouts

`third_party/refs/` (git-ignored) holds shallow, read-only clones. **Every pass sweeps all of them
for its blockers** (`python3 tools/ref_search.py '<pattern>'`) and records the result, hits and
misses, in [BLOCKER-REFERENCES.md](BLOCKER-REFERENCES.md). Nothing here is vendored, copied or linked
into the build unless a later pass says so explicitly, keeps the upstream licence header and records
the change in `gpu/VENDOR.txt` or next to the file.

| Checkout | Licence | What it is | What it is used for here |
| --- | --- | --- | --- |
| `shadPS4` | GPL-2.0 | PS4 emulator, C++ | HLE module behaviour (incl. `gnmdriver/`, `ajm/ajm_mp3.cpp`, `ajm_at9.h`) and, through bbport, the video core `gpu/` will be built from |
| `bbport` (`bloodborne_pc`) | GPL-2.0 | PS4 → PC port of Bloodborne | The runtime model this project follows (`src/runtime_*.c`, pad, services) |
| `Ryty` | GPL-2.0 | PS4/PS5 → native porting tool, C++ | Per-export implementations to adapt: `libSceSaveDataDialog/Export.cpp`, `libScePad/Export.cpp`, `libSceAudiodec/src/Codecs.cpp` |
| `GPCS4` | GPL-2.0 | PS4 emulator | Module registration and `sceGnm*` API shape (`Emulator/RegisterModules.cpp`, `SceModules/ScePad/`) |
| `RyGT` | GPL-2.0 | PS4 → PC recompilation of Gran Turismo Sport (`CUSA03220`) and Gran Turismo 7 (`CUSA24769`) on the Ryty runtime, with the renderer in-tree; the successor of the `Ryty` checkout and a much larger `core/libs/prx` library set | Per-export behaviour for the libraries this port models: `libSceNpManager` (RytyNet's signed-in presence), `libSceSaveData`, `libSceSystemService`, `libScePad`, kernel event queues and libc exception/allocation paths |
| `Kyty` | MIT | PS4/PS5 emulator, C++ | Dialog and audio emulation (`src/Dialog.cpp`, `src/Audio.cpp`) |
| `fpPS4` | LGPL | PS4 emulator | Shader/audio tooling; no Pad/SaveData coverage |
| `obliteration` | Apache-2.0 | PS4 **kernel** rewritten in Rust | Kernel-side reference only: memory, threads, event queues, module loading. No userland Pad/GNM/SaveData |
| `opengnm` | MIT | Clean `sceGnm*`/`sceGpa*` drop-in API | GNM API surface and tests (`tests/test_api.c`) |
| `opengnm-stack` | MIT | Full open graphics stack for GNM title bring-up | Stack layout for the GNM→Vulkan modelling |
| `vulkan-ps4` | MIT | Vulkan ICD that translates PS4 graphics | ICD/device/queue shape (`src/vk_ps4_device.c`) |
| `resogun-recomp` | GPL-2.0 | PS4 recompilation of Resogun | A second working PS4 recomp: runtime, pad, GPU structure (`src/runtime*.c`, `gpu/`) |
| `PopCapFramework` | no licence file in the checkout | PopCap's public Sexy App Framework source | **Read-only, no code**: engine message plumbing (`SexyAppFramework/SexyAppBase.cpp`). Ships no PS4 screen router |
| `peggle2recomp` (`Tacitts/Peggle2Recomp`) | GPL-3.0 | The Xbox 360 build of the same game | Game boot order and failure modes only; different CPU/OS |
| `uplift` | idc, permissive | PS4 binary → ELF lifting tooling | Decryption/ELF handling for `tools/` |
| `ChonkyStation4` | GPL-2.0 | PS4 emulator in C# | HLE implementations to adapt: `OS/Libraries/SceSaveDataDialog/SceSaveDataDialog.cpp` (complete status semantics + NIDs), `ScePad/`, `SceComposite/` |
| `orbital-qemu` | GPL-2.0 | QEMU fork emulating the PS4 (sparse checkout: `hw/ps4`) | `hw/ps4/liverpool/gca/gcn_translator.cpp` (**GCN → SPIR-V**, 928 lines) plus `gcn_disasm`/`gcn_analyzer`: the reference for decoding and lifting guest shaders |
| `OrbisGL` | MIT | PS4 GUI framework (homebrew) | How a PS4 title drives GNM for 2D composition; UI-less reference for the draw path |
| `liborbis` | no top-level licence file in the checkout | orbisdev homebrew libraries and samples | Real client-side call shapes (`liborbisPad/source/orbisPad.c` calls `scePadOpen` and fills the pad data struct) |
| `oosdk_libraries` | per-subproject (zlib, libpng, libogg/vorbis); no top-level file | OpenOrbis SDK: ported open-source libraries built for Orbis | Build/link conventions for Orbis user libraries. **Not** an HLE source: it is what a title links, not what the system provides |
| `EmuFive` | GPL-2.0 | PS4 emulator | Second emulator opinion for HLE; no Pad/SaveDataDialog coverage found in the sweep |
| `peggle2-nx` (ChanseyIsTheBest, outside `third_party/refs/`) | GPL-3.0 | Native Nintendo Switch port of the Xbox 360 build of the same game, with the PS4 content converted into it | **Read-only, no code**: the PS4 texture layout (`lib/conv/ptx.js`, `tools/ps4_dlc/ptx.py`: 8x8-block Morton tiles) and the archive/atlas notes in `docs/peggle2-notes.md`. GPL-3.0 against this project's GPL-2.0, so behaviour only, reimplemented |

`Ryty`, `Kyty`, `GPCS4`, `resogun-recomp` and `peggle2recomp` are copyleft: behaviour is read and
reimplemented, code is only copied where the licence is honoured and the notice travels with it.

## Supporting references

| Source | Used for |
| --- | --- |
| [ps4libdoc](https://github.com/idc/ps4libdoc) | NID → function-name dictionaries, so a crash names a function |
| [OpenOrbis](https://github.com/OpenOrbis) | PS4 executable and toolchain documentation |
| [ps4-pkg-tools](https://github.com/xXJSONDeruloXx/ps4-pkg-tools) | producing the extracted, decrypted dump this project expects (user-side only) |
| [shadPS4 patch files](https://github.com/shadps4-emu/shadPS4/tree/main/patches) | the patch XML schema and community conventions |
| PopCap RSB format notes (community) | decoding `main.rsb` for `tools/`, not for the runtime |
| RakNet / PopNet notes | understanding the game's own network transport, for M6 |

## Cross-version references

| Source | Used for |
| --- | --- |
| [Tacitts/Peggle2Recomp](https://github.com/Tacitts/Peggle2Recomp) (GPL-3.0) | *The same game on Xbox 360*, statically recompiled from `Default.xex` with XenonRecomp. Not a PS4 reference: different CPU (PowerPC), different OS (Xam/xboxkrnl), different executable (`.xex`, base `0x82000000`), and none of its addresses, NIDs or loader behaviour transfer. What transfers is the **game's own boot order and module usage** — measured on their build and cross-checked against this dump's strings (ARCHITECTURE.md, "What to expect on the way up") — plus the failure modes they hit: RakNet failing tears down the app object, and a missing notification listener parks Wwise's command queue. No code is copied. |

Its `docs/DEVELOPMENT.md` is the useful part (status table, per-subsystem notes,
"What the game does on boot"); `runtime/` is an Xbox kernel (`Nt*`, `Xam*`,
`Vd*`) that has no counterpart here, and `ppc/` is generated PowerPC.

## What is deliberately not used

- **PS4Recomp's ARM64 lifter and Metal backend.** Wrong target.
- **A general emulator's kernel emulation.** bbport's conclusion, adopted here:
  implement the observed calls, not a PS4.
- **Sony SDK headers, libraries or firmware.** Not available, not redistributed,
  not needed: signatures come from call sites and from the community dictionaries
  above.
- **NVIDIA DLSS / AMD FSR SDKs.** Out of scope for a 2D title (ROADMAP non-goals).

## Citing upstream in code

A file that is a derivative keeps the original copyright header, gets a
`Derived from: <project> <path> @ <commit>` line under it, and its local changes
are listed in `gpu/VENDOR.txt` or in a `.patch` next to the file.
