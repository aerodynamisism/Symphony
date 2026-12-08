# Legal

## Not distributed

This repository contains no game content and no Sony content:

- no `eboot.bin`, no `libc.prx`, no `libSceFios2.prx`, no `main.rsb`, no
  extracted textures, audio, fonts or level data;
- no PS4 firmware, system libraries, decryption keys, keystone or licence files;
- no disassembly or decompilation output of the game's code;
- no tooling that decrypts a PKG or bypasses a signature. Producing a usable dump
  is the user's step, with their own copy (see `docs/GAME_FILES.md` for what the
  port expects to find).

`Game/` (the dump under `Game/CUSA00743/` and the add-ons under `Game/DLC/`), `addcont/`, `out/`, `user/`
are ignored by git for exactly
this reason. `.gitignore` is not a suggestion: attaching a dump to an issue helps
nobody and endangers the project.

## Trademarks

"PlayStation", "PS4" and "Orbis OS" are trademarks of Sony Interactive
Entertainment Inc. Peggle is a trademark of PopCap Games / Electronic Arts. This
project is an independent interoperability effort and is not affiliated with,
endorsed by or sponsored by any of them.

## Licence position

Symphony is licensed under **GPL-2.0**. The full text is in
[LICENSE](../LICENSE).

The choice follows from what the code derives from. The design borrows heavily
from two GPL-2.0 projects
([PS4Recomp](https://github.com/wie-project/PS4Recomp),
[bbport](https://github.com/deadinside28/bloodborne_pc)) and `gpu/` is planned as
a derivative of GPL-2.0 shadPS4 code. The copyright of every upstream author is
preserved in each derived file, and a new file may not be added under a licence
that cannot be combined with GPL-2.0.

The one exception is the vendored ATRAC9 decoder in `third_party/libatrac9`: it
stays under its own MIT licence, with its `LICENSE` file intact, because MIT is
compatible with GPL-2.0.

## Interoperability

Implementing the observable behaviour of a system library, using only
documentation, call traces and the user's own copy of the game, is the standard
basis for a port like this one (Wine, DXVK, and the projects in REFERENCES.md do
the same). What is not done here: copying Sony's implementation, shipping Sony's
binaries, or using leaked SDK material. If a contribution appears to have been
produced from such material, it is rejected.

## Reporting a problem

If you hold a right in material that appears in this repository, open an issue
with the file and the claim. Material is removed first and discussed afterwards.

## Vendored reference trees and what derives from them

`third_party/refs/shadPS4` and `third_party/refs/Ryty` are kept as **reference trees**: nothing in
them is compiled into `p2core` or linked into the runtime. They are read for measured layouts and
API semantics, and the derived C in `src/` says which file it came from.

Ryty is GPL-2.0, so the file that ports its AJM/ATRAC9 job model
(`src/runtime/modules/libajm.c`) is a GPL-2.0 derivative, and the root `LICENSE` covers it. The
decoder it drives is LibAtrac9, MIT, vendored in
`third_party/libatrac9` with its upstream licence intact and its provenance in
`third_party/libatrac9/PROVENANCE-symphony.md`.

Nothing copyrighted from Sony is vendored: no SDK headers, no PRX modules, no game data.

`third_party/refs/Kyty` (MIT) and `third_party/refs/fpPS4` (LGPL-2.1) were added as further
reference trees under the same rule: they are read, not built or linked. Each carries a
`PROVENANCE-symphony.md` naming the paths that matter for this port and whether anything has been
taken from it.

`third_party/refs/uplift` (MIT, Orbis kernel HLE) is a further reference tree under the same rule:
read, not linked, with its `PROVENANCE-symphony.md` naming the syscall and kernel-object sources.
