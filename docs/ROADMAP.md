# Roadmap

Phases are sequential; each has an exit criterion that can be checked, not a
feeling. A phase that "mostly works" is not finished, because the next phase
builds on it.

## M0 — Scaffold (this repository) — done

Layout, build, docs, dump inspection, image preparation, loader, unit tests.

Exit: `cmake --build build && ctest` green; `p2probe CUSA00743` reports a usable
dump; `scripts/prepare.py` writes `out/game_image.bin` and records the layout
(`image_base`) that GAME_FILES.md documents.

## M1 — Boot to the entry point — done

Map the image, install a module table, and jump. The first objective is not a
frame: it is reaching the game's own `main` and logging the first import it
cannot resolve. Met (the 2026-12-04 run: `main` at guest `0x19b100` reached, its
imports served or named); the phase state in docs/boot-progress.json has said
`done` since then, and this header now agrees.

Done: container layout derived from the SELF entry table (`image_base = 0x67f0`,
GAME_FILES.md), biased load with all 25,596 relocations applied, 514 import
stubs plus 2,115 GOT slots routed to a dispatcher that names them by library and
NID from the image's own tables, the reference entry contract (params block,
exit callback, 8 MiB guest stack, FS = guest TCB), syscall trap, guest-address
fault reporting (BOOTLOG.md).

State: the entry runs its constructor chain to completion (645 entries, 3,670
`__cxa_atexit` registrations) and calls `main` at guest `0x19b100`; 44,520 of
44,721 import calls are served by 64 implemented exports across `libc` and
`libkernel`. It stops inside `main` at guest `0x69565b`, where an index of `0x1002`
is used past the end of a table the game built — not at an unresolved NID any
more. The next measurement is that index's caller (`0x19b141`, inside `main`)
and the two most frequent unimplemented NIDs the trace still names.

## M2 — Runtime spine — done (2026-12-05, (ay))

`libc` (linked or reimplemented, see MODULES.md), `libSceFios2` serving `/app0`,
`libScePosix`, `libSceRtc`, `libSceUserService`, `libSceSystemService`,
`libSceSysmodule`, threads and synchronisation. Patch compiler (`scripts/patches.py`).

Exit: the game opens and fully reads `/app0/game_data/main.rsb`, loads its first
RSB group (`P2_RSB_TRACE` proves it), and blocks in `libSceVideoOut` waiting for
an output that does not exist yet.

Met as of 2026-12-05 (ay), with the third clause superseded by the boot's own
progress: `P2_RSB_TRACE=1` shows `main.rsb` opened and read end to end (header
`0x800`, directory `0xa6800`, manifest group `0x629000` at `0x8981a000`, then six
further group loads decompressed by the guest's own `DecompressionThreadProc`
threads), and the display came up in (x) — the boot is now past "waiting for an
output" and into renderer bring-up, which is M3's entry. The runtime spine serves
every libc/libkernel call the measured runs make: 216 exports, 16 answered-0
calls remaining, all named and all belonging to M5/M6 modules (AppContent, Ajm,
Np*, Net, Ssl, Http, dialogs — docs/MODULES.md lists them). The pass also
corrected three registration bugs the docs had recorded as done: the safe-area
NID (the real export had never run), `sem_timedwait` (one nibble off), and the
discarded pthread key. Evidence: docs/BOOTLOG.md (ay).


### 2026-12-05 — asset mount reached, render loop not yet

libSceFios2 is implemented over the host `/app0` tree (sync and async), so the
engine reads `main.rsb` (2,313,433,088 bytes), parses its directory
(`LoadResStreamPackage: 6ms`) and sets up VideoOut (port 1, 2 frame buffers).
The M2 exit criterion is met as of 2026-12-05 (x): the guest's own `sceFiosFHSeek`/`sceFiosFHRead` calls
read `properties\resources.rton` out of group 492 at offset `0x8981a000` (size `0x629000`), and the
engine runs on past it into its asset and display setup. What remains for M3 is a frame: the engine
registers two buffers and never submits a flip: its main thread polls a start-up byte of its own app
object at guest `0x642a69`/`0x642ab7` (`cmpb $0x0,0x11(%r13)`, 10 ms sleeps in between) while every other
guest thread is parked. That object is now identified (one device, vtable `0x40c437c0`, update
`0x40767c30`) and a page write watch shows nothing writes its flag byte during a run, so the missing
pieces are the renderer (GNM command processing plus flip/vblank delivery) and a traced path through the
engine's start-up that reaches the flag's writer — not an unanswered import, and no
frame is submitted. M3 has not started.

### 2026-12-05 (b) — threads start, the guest's stack protector stops the run

Real host threads now run the engine's `AK::IOThread` (guest `0x69f5a0`), but the
engine's pthread_create wrapper trips its own stack-protector check at guest
`0x8d7bc7` right after `scePthreadCreate` returns, and `__stack_chk_fail` stops the
run at 44,649 imports. That check was previously silent (the import answered 0), so
M2's exit criterion is unchanged in substance: resource loading and the frame loop are
still not reached, and no frame is submitted.

### 2026-12-05 (c) — canary clobber fixed, worker threads still unstable

`scePthreadAttrInit` was overwriting the caller's stack canary (the guest attribute is
a pointer, not a 0x30-byte struct); that is fixed and thread start-up completes.
Worker threads (`AK::IOThread`, `AK::BankManager`) run guest code but share the main
TCB, so a worker trips the canary and the two runs do not match. Resource loading and
the frame loop are still not reached; no frame is submitted.

### 2026-12-05 (d) — threads deterministic; stop moved to audio

Per-thread TCBs and event flags removed the nondeterminism: two runs now stop at the
same guest instruction (`0x6b94a5`) with 0 trapped syscalls and no canary trip. The
stop is the audio sink's null device member, i.e. unimplemented `libSceAudioOut`.

### 2026-12-05 (e) — correction: the 0x6b94a5 null is not AudioOut

No AudioOut import is called on the faulting path; the null at `0x60(%r12)` is an
unfinished member of a heap object. Runs are not deterministic again (double free in
one, NULL-member fault in the other), so no phase advances this pass.

### 2026-12-05 (f) — the double free is deterministic

A release ring proves ~80 guest blocks are freed twice per run in the same order:
an ownership bug, not a scheduling race. The two owners still have to be named.

### 2026-12-05 (g) — releases are attributed; the bug is single-threaded

Every double free is on one thread and one owner address is not a call site, so the
second release bypasses the import path. The heap ownership rule cannot be corrected
until that path is identified.

### 2026-12-05 (h) — host stack names the second release path

The second release is a guest `free` import whose return address (`0x4154a02a`) is not
text but image data, so the guest frame at that point is corrupt or mis-stored. That is
the next thing to fix; no phase advances.

### 2026-12-05 (i) — the second owner is operator delete, from real call sites

All 84 second releases enter through `libc._ZdlPv` at genuine guest sites, so one block
is deleted from two different places: the allocator handed one address to two owners, or
a delete NID is mapped wrong. The release ring is still a detector and must be replaced.

### 2026-12-05 (j) — suppression ring deleted, ownership rule restored

The heap releases a block exactly once and the ring is gone. Measured: zero double-free
reports, no glibc abort, but the runs still diverge (SIGSEGV 0x10 vs exit 70).

### 2026-12-05 (k) — the heap releases each block once

The allocation ledger shows zero repeated releases in both runs; the old reports were a
recycled raw address. The remaining defect is run-to-run divergence (exit 70 vs 139).

### 2026-12-05 (l) — event-flag condition-variable lifetime fixed

Destroying a flag's condition variable under a waiting thread aborted glibc; the slot now
lives for the process. Three runs: no abort, but exits still split (70 vs 139).

### 2026-12-05 (m) — host-pointer thread ids and a start-record UAF fixed

Guest thread ids are small indices now, and the thread start record is not freed by the
child while the creator still writes it. No unaligned-chunk free remains; runs still
split (139 vs 70).

### 2026-12-05 (n) — event-flag create ABI fixed, the runs converge

`sceKernelCreateEventFlag` was answering `-1` because the runtime read its out pointer
from the fourth slot while this guest uses the 4.0-and-later shape with the out pointer
first (`obj+0x40`, then the image string `"AkEvent"`). The BankManager worker therefore had
no event flag at all: `sceKernelWaitEventFlag(0x0, 1, 0x12)` answered `-1` on every pass and
the thread spun into an object its creator had not finished filling. With both shapes
handled, create returns 0 (handle 1) and the wait returns 0.

Measured on one build (0 warnings, `ctest` 100% of 2), two back-to-back runs: **both exit
139, both serve 44,875 imports, both fault at address `0x10`** with the same last import
(`#472 sceKernelWaitEventFlag` from guest `0x6b93d0`). The runs converge; the frame loop is
still not reached, the fault now being libc dereferencing a NULL (`mov 0x10(%rbx),%eax`,
`rbx = 0`, libc offset `0x17105d`). No PPM and no `resources.rton` request yet. The M2 exit
criterion remains open.

### 2026-12-05 (o) — import boundary, thread exit, semaphores and errno fixed; no fault left

Four producers, all measured: the trampoline's continuation was a single global shared by
every guest thread (a thread resumed at another call's return address — guest `0x69565b`
with `r12 = 0x406b9390`, and `0x8bb397` with `r13 = 0`); a guest thread body returned with
FS still on the guest TCB, so glibc's thread-exit cleanup faulted in `__res_iclose`; the
POSIX semaphore calls treated the guest's `sem_t` address as an internal handle and answered
EINVAL; and `__error` (`0xF41703CA43E6A352`) was unimplemented, so the guest read address 0
at `0x907e39`.

Measured: build 0 warnings, `ctest` 100% of 2, two back-to-back runs **exit 0 with 109,633
import calls each and no SIGSEGV**, logs identical apart from timestamps; the BankManager
event flag is created (handle 1) and its wait returns 0 in both. The boot now ends at the
timeout inside `sceNetCtlCheckCallback` (`0x890C378903E1BD44`) plus a 100 ms usleep at guest
`0x3a0400`, waiting for a network event nothing dispatches. No frame loop, no PPM, no
`resources.rton` request yet: the M2 exit criterion stays open.

### 2026-12-05 (p) — libSceNetCtl delivers real host state; boot reaches the asset layer

`libSceNetCtl` was the producer behind the `0x3a0400` pump: the engine registers its own
dispatcher (guest `0x4039ddd0`) and then waits for an event nothing ever sent. The module is
now real — registry, `sceNetCtlGetState` from the host's interfaces, and `CheckCallback`
delivering an event when the host's state changed, with the callback entered through
`p2_hle_call_guest()` under the calling guest thread's FS. Three more producers fell out of
following the boot: host errno numbers were being stored where the guest compares them
against PS4 numbering (ETIMEDOUT 110 vs 0x3c) and `sem_timedwait` was unimplemented, so it
answered *success* without waiting; the guest-pointer probe's page cache was process-wide
and two threads left an answer for the wrong page; the Fios handle/operation tables had no
lock.

Measured: build 0 warnings, `ctest` 100% of 2, two back-to-back runs **exit 0 with 111,631
import calls each and no SIGSEGV**, logs identical apart from addresses and timestamps. The
BankManager flag is created (`"AkEvent"`, attr 0x20, handle 1) and its wait returns 0 in
both; the NetCtl callback is invoked with event 2 (host connected) in both. After that the
engine creates `BinkAsy1..4` and reaches the asset layer, where it stops: three Fios calls on
`main.rsb`, then `LoadResStreamPackage`, then `Unable to read resource file:
properties\resources.rton`, then `OrbisAppDriver::DoExit(): 0`, after which every thread is
idle in libc. `out/frames` is empty (0 PPM) — still no frame loop, so M2's exit criterion
and M3 stay open. Open too: one run in three aborts in the host allocator
(`free(): double free detected in tcache 2`, or the same inside `getifaddrs`).

### 2026-12-05 (q) — the allocator abort was our TLS base; the asset stop has a name

The intermittent `free(): unaligned chunk detected in tcache 2` / `double free detected in
tcache 2` was not a guest-heap overrun. `p2_import_call` put back one process-wide glibc TLS
base, captured on the main thread, around every import; glibc keeps the tcache and the arena
pointer behind FS, so every import on `AK::IOThread`, `BankManager`, `BinkAsy1..4` and
`CheckCallbackThread` allocated and freed through the main thread's cache. The base is now
per host thread.

Measured: 2 of 6 runs died before the fix (a SIGSEGV with `rip` in host code after a nested
`sceNetCtlGetState`, and one tcache abort right after `BinkAsy3` was created); **8 of 8 runs
exit 0** after it, at 110,633 or 110,635 import calls, with the BankManager flag wait and the
NetCtl event 2 delivered in all eight. The asset stop is now produced by a named export:
`sceFiosFileGetSizeSync("/app0/game_data/properties/resources.rton")` returns -1 from guest
`0x5ef15c`, because that name is not in the directory the engine read (493 file names, 493
group records) — it lives in `__MANIFESTGROUP__`, id 492, 6,459,392 bytes at `0x8981a000`,
which the engine never reads. `out/frames` is empty (0 PPM): M2's exit criterion and M3 stay
open.

## M3 — First frame

`gpu/`: command processor, GCN decode, shader translation, textures, presenter;
plus `libSceVideoOut`, `libSceGnm`, `libSceGnmDriver`, `libSceGpuAddress`,
`libSceShaderBinary`.

Exit: the PopCap logo animation renders at a stable frame rate with no Vulkan
validation errors, and a frame capture shows the expected geometry.

2026-12-06 (dq): G0's evidence is collected and the phase still has not started - no draw executes and the
presented frame is uniform. `P2_GPU_DUMP=1` now writes every submitted command buffer and every bound shader
binary, and `tools/gpu_dump.py` decodes both: three programs (VS 28 instructions, solid PS 13, textured PS 26
with one `IMAGE_SAMPLE`), 8 `IT_DRAW_INDEX_AUTO` of 4-6 indices and 2 instances per buffer, render targets named
by `CB_COLOR0_BASE`. The same pass found that the type-3 packet length is one of two readings; settling it is
the first move of the phase, ahead of any vertex fetch (docs/GRAPHICS.md).

## M4 — Playable

`libSceAudioOut` (and `libSceAjm` now that the trace shows ATRAC9 — done in (eq)), `libScePad` with
keyboard mapping, input latency fixed, menus and one level playable end to end.

Exit: start a game from the menu, finish a level, with sound and gamepad.

The module surface is complete as of 2026-12-05 (ay): `libSceAudioOut` has been
served since (w)/(y) (the `Outputs` ABI, queue-depth pacing), and `libScePad` is
now implemented over the host keyboard — all eight exports the game imports, with
the `OrbisPadData` layout pinned by `tests/test_pad.c` (docs/MODULES.md has the
key map). The phase's exit criterion stays open because it needs a frame: the
guest has called only `scePadInit` so far, because it stops in the renderer
before the menu exists. Input latency is unmeasured until a real pad read is on
the frame path.

## M5 — Saves, DLC, settings — in progress (2026-12-09 (ks))

`libSceSaveData` + `SaveDataDialog` writing PS4-format saves, `libSceAppContent`
for the five add-ons in `DLC/`, launcher (game folder, settings, controllers),
`user/` layout.

Landed so far: `libSceAppContent` is real. Initialize writes the boot record's `attr`,
`sceAppContentAppParamGetInt` answers the SKU flag and reads `USER_DEFINED_PARAM_1..4`
from the application's own `sce_sys/param.sfo` (the guest asks id 1 = 743), and
`sceAppContentGetAddcontInfoList` enumerates `<parent of the game folder>/DLC/<title id>/
<label>/sce_sys/param.sfo` — five entries in this dump, each reported Installed (4) — with
the reference's count-query and `hit_num` semantics. `libSceSaveData` itself, the
save-data dialog's file side, the launcher and the `user/` layout are still planned.

Exit (unchanged, not met): progress survives a restart; an add-on's content is visible in game.
The inventory is answered, but nothing yet mounts an add-on's content and the game does not
reach its front end, so visibility in game cannot be measured.

## M6 — Polish and online

`libSceNpTrophy`, dialogs, `libSceNet`/`libSceNetCtl` for RakNet, graceful failure
for `libSceNp*`, packaging (AppImage/folder zip), performance pass.

Exit: a build someone else can install and play without reading this repository.

## Non-goals

- macOS/ARM64 (that is PS4Recomp's problem), and therefore an x86-64→ARM64
  translator of our own.
- Upscaling (FSR/DLSS), frame generation, HDR, ultrawide: a 2D title gains
  nothing and the support surface explodes.
- A general PS4 emulator. If a module is not needed by Peggle 2, it is not in
  scope, however tempting a "generic" implementation looks.
- Modding API. Loose-file overrides may come later; a plugin SDK will not.

2026-12-05 (ac): the start-up gate is open. The driver's worker thread is created for real
(`libScePosix.pthread_create` and its four attribute calls, previously unimplemented and answered with 0),
it runs the ready handler at guest `0x642e70`, and guest `0x642ea5` writes the engine's `+0x11`. The phase
"engine start-up" therefore moves from *blocked on a gate nobody writes* to *renderer bring-up*: the first
device update faults at guest `0x34b142`, reading a null `+0x68` of the object the engine stored at `+0x88`.
Exit criteria for the next phase are unchanged — a guest `sceVideoOutSubmitFlip` with a decodable,
non-uniform capture in `out/frames` — and the entry point is that fault.

2026-12-09 (ks): M5's content half starts. `libSceNpManager` (register/pump/deliver the NP state callback,
`sceNpGetNpId`/`GetOnlineId` signed out), `libSceAppContent` (initialize, app params from `param.sfo`,
add-on inventory from `DLC/`) and `sceSystemServiceReceiveEvent` (NO_EVENT instead of a lying success) are
implemented and covered by `ctest np`; measured 296 exports, no unimplemented import reached, 59.6 flips/s
in a plain 20 s run. The title gate is unchanged (`gate=0`, `module+0x30=0`, `s68=0`), so M3 is still the
blocking phase and the next measurement is screen record 1's show callback (`*0x28(table+0x90)` in
`0x408072d0`).

2026-12-05 (ad): renderer bring-up is past "no code runs" and into data ownership: the device update reaches
the engine's shader-constant pass (`MISC:VERTEXSHADERCONST[49]`) and then walks a hash-map entry that has
already been freed (guest `0x2fa2a9` fills `+0x88` from the container at `+0x278`; probe `0x363d50`). The
phase exit criteria are unchanged (a guest `sceVideoOutSubmitFlip` with a decodable, non-uniform capture in
`out/frames`); the entry point is now the lifetime of that map entry, not the renderer's code path.

2026-12-05 (ae): the renderer stop is a lifetime question that is now closed in one direction — the resource
is alive, registered, and never initialised (fill + watch evidence). The open question moved to start-up
order: the handler thread for entry `0x40642e70` and the device pump both run, and which one reaches its
read first decides whether the run stops in the guest (`0x34b142`) or earlier in a diagnostic path. The
phase exit criteria are unchanged (guest `sceVideoOutSubmitFlip` with a decodable, non-uniform capture).

2026-12-05 (af): the renderer phase moved for the first time in several passes — the hard fault that blocked
it was a missing libc `strtol` returning 0 for every parse, not the object lifetime question of (ad)/(ae).
The guest now boots through resource loading (14 920 named `IMAGE_*` resources) and reaches its own
shutdown, where it aborts on a stack canary in the `DoExit` path. The exit criteria are unchanged: a guest
`sceVideoOutSubmitFlip` with a decodable, non-uniform capture in `out/frames`; the entry point is now that
canary overwrite, then the first device update.

2026-12-05 (ay): with the runtime spine closed (M2 done), the renderer's entry point is measured again:
the boot reads `main.rsb` end to end, decompresses seven group loads with `DecompressionThreadProc`
threads, and stops at guest `0x82af4a` — a NULL read in the game's own 48-byte-stride record walk during
group decompression. The exit criteria are unchanged: a guest `sceVideoOutSubmitFlip` with a decodable,
non-uniform capture in `out/frames`; the entry point is naming the container that walk dereferences.

2026-12-06 (az): the (ay) reading of that stop is superseded. The fault at `0x82af4a` was the loader
storing a 16-byte call thunk in a `R_X86_64_GLOB_DAT` slot whose symbol is `STT_OBJECT`, so the guest read
thunk bytes as a pointer; the loader now serves data imports from a measured object table (1 of 20
distinct data imports implemented, `_ZNSt13_Regex_traitsIwE6_NamesE`, shape and contents read out of
`sce_module/libc.prx`). The boot moves past that point into the game's own regex engine and stops at guest
`0x828c3a` because libc `0x516C8BE8AA11F7A5` (`std::__throw_regex_error`, `[[noreturn]]`) is answered with
0. The phase's exit criteria are unchanged — a guest `sceVideoOutSubmitFlip` with a decodable, non-uniform
capture in `out/frames` — and the entry point is that noreturn throw: it is a mechanism the runtime is
missing, not a number.

2026-12-06 (ba): the noreturn throw is a real exception, and the game catches it. The runtime registers the
image's `.eh_frame` (guest `0xa760c8`, from `PT_GNU_EH_FRAME`) with the host unwinder, fills the 429 CIE
personality slots, synthesizes an FDE for its own import trampoline, and forwards the imported C++ ABI
(`__cxa_throw`, `__cxa_begin_catch`, `__cxa_end_catch`, `__cxa_rethrow`, `__cxa_allocate_exception`,
`_Unwind_Resume`); `std::__throw_regex_error` throws a host `std::regex_error`, matched by the guest's LSDA
filter on the `St11regex_error` name. Measured, twice: exit 134, no SIGSEGV, so the `0x828c3a` fault is
gone. The guest's own handler (FDE `0x828640..0x828816`, call site `0x8286ba`) runs `__cxa_begin_catch` and
then `__cxa_rethrow` by design, and the image's unwind data names no handler above it (cleanup-only entries,
then the entry at `0x364510` with no LSDA), so the exception leaves the guest and `std::terminate` prints the
23-frame chain. The pattern it was compiling (`\\n` at guest `0x968f3e`) compiles on the host's libstdc++, so
that throw is spurious: the next entry point is the engine's class-name lookup for the escape character
itself, i.e. why a valid pattern is rejected. The phase's exit criteria are unchanged — a guest
`sceVideoOutSubmitFlip` with a decodable, non-uniform capture in `out/frames`.

2026-12-06 (bb): the rejection is the guest's own escape rule, measured. At the escape handler (guest
`0x829490`) `_M_current` is the escaped `\` at `0x968f40`, the end is the game's own `0x968f44`; the escape
map (`0x82bb20`) rejects it, the class lookup (`0x82b910` -> `lookup_classname@0x82af20`) finds no class for
the one-unit span, and `0x8294ec` calls `__throw_regex_error(2)` — with **no import call between the compile
and the throw**. Patched copies of the image (diagnostic only, in `/tmp`, deleted) show the rule is general:
`\.n` throws identically, while `\nn` and `.*n` compile and the run serves ~17M calls and exits 0.
`_ZSt21_sceLibcClassicLocale` (`0x428A35EF9220FBF9`, 19 slots) was still a thunk and is now served as the
host classic locale's `_Impl` under the same ABI; measured effect on this stop: none, in two runs. The phase's
exit criteria are unchanged — a guest `sceVideoOutSubmitFlip` with a decodable, non-uniform capture in
`out/frames` — and the entry point is the state the scanner's dispatch reads (the flags test at
`0x8294c8`), not a missing export on the call path.

2026-12-06 (cc): the escape dispatch is decoded and the locale bridge is dropped. gdb's
`rwatch` on the (bb) classic-locale object never fired before the terminate, so the guest never
read it and the host-`_Impl` bridge is removed (`1 data import slot(s)` again). The unescape
helper (`0x3564c0`) compiles its pattern at `0x356520` *before* touching the text, so the input
string — a 5-unit string from the game's own string-table path, not the `main.rsb` bytes the
run reads — cannot be the cause. The handler itself (`0x829490`) has no identity-escape branch:
digit/backref gate `+0x91` bit 0, escape map, class gate `+0x92` bit 1, then
`__throw_regex_error(2)` at `0x8294f9`; at the throw both gates read set (`0x5d`, `0x77`) and
the scanner's flags word at `+0x90` reads `0x08775dfb`. The phase's exit criteria are unchanged
— a guest `sceVideoOutSubmitFlip` with a decodable, non-uniform capture in `out/frames` — and
the entry point is what writes that flags word during compile.

2026-12-06 (de): the word's writer is found, and it is the guest. A write watchpoint on
`scanner+0x90` recorded 4,069 writes and its last guest hit is `0x82c101`, the jump after
`movl $0x8775dfb,0x90(%rbx)` at `0x82c0f7`: a mode-preset table selected by the game's own
`flags & 0x3f` (`0x08775dfb` modes 0/1, `0x6e000300` basic, `0x7080001b` extended, `0x7181a01b`
awk, `0x6e080304` grep). So `0x08775dfb` is the ECMAScript preset, reproduced faithfully — (dd)'s
"host artifact" conclusion is superseded. The image's character unit is 16-bit (the pattern at
`0x968f3e` is `5c00 5c00 6e00`, three units, and the scanner reads `movzwl 0x88(%rbx)`), and in
the ECMAScript preset the escape map (`0x82bb20`, mode bit `0x10000`) and class lookup
(`0x82b910`) both run and neither accepts `\\`; no preset has a bit ECMAScript lacks. The phase's
exit criteria are unchanged — a guest `sceVideoOutSubmitFlip` with a decodable, non-uniform
capture in `out/frames` — and the entry point is now why `0x35533a` reaches the unescaper at all,
which is a caller-data question rather than an emulation one.

2026-12-06 (df): the caller chain is measured end to end and no emulator divergence is left in it.
The unescaper is selected by a 4-way parse-mode dispatch in the parser at `0x356a70`
(`eax = -0x160(%rbp); cmp $3; jmp *(%r14,%rax,4)`), case 1 = `0x356c09 -> 0x354fa0 -> 0x355280 ->
0x3564c0`, and gdb at `0x40356c09` reads `mode = 1`. The unwind tables give **cleanup-only** call
sites for every frame in the chain (`0x356a70` call-site `0x160..0x1c7` → `0x356c39` action 0;
`0x355280` `0x9c..0xba` → `0x35542b` action 0; `0x354fa0` `0x0..0x44` action 0; `0x19b141` LSDA
`0x9eed50` cleanup-only; `0x364510` no LSDA), so a console reaching case 1 terminates the same way.
Every branch input measures as guest-derived: flags `1` (guest register), pattern = image bytes
`5c 00 5c 00 6e 00`, mode word from guest `0x82c0f7`, parser mode from the parse, no import on the
compile path, guest stack a fresh zeroed `mmap`. The phase's exit criteria are unchanged — a guest
`sceVideoOutSubmitFlip` with a decodable, non-uniform capture in `out/frames` — and the entry point
is a hardware capture of whether case 1 runs at `0x356c09` at startup and with which mode.

2026-12-06 (dg): the call boundary is priced and cut, and one guest-memory store is fixed. The HLE
boundary re-derived per-call facts that belong to the stub index (string-table walk, 223-entry HLE
scan, pointer-argument rule, two report `snprintf()`s, two `getenv()`s); it resolves them once per
index now. Measured on the guest's own timer for the same 37,940 resource names, `ParseResourcesFile`
went 23963 ms -> 13429/13442 ms, and import throughput 613 k/s -> 1.10 M/s. The pass also found and
fixed a store that had always landed inside guest memory: a thread-local was written while FS still
held the guest TCB, and glibc's negative TLS offsets put the TCB address into the guest stack. The
phase's exit criteria are unchanged — a guest `sceVideoOutSubmitFlip` with a decodable, non-uniform
capture in `out/frames` — and the boot still stops where (df) measured it. Frame-loop budget is the
next thing this figure feeds: at 1.10 M/s an import costs ~0.9 us, so a frame that makes a few
thousand HLE calls would fit, but the boundary still makes three syscalls per call
(`docs/BOOTLOG.md` (dg), next measurement).

2026-12-06 (dh): an import now makes no syscall, and (dg)'s register pin is removed because the
watchpoint showed the clobber was the handler's own thread-local store, not a re-read of the
trampoline's stack argument. FS switches use `rdfsbase`/`wrfsbase` (probed once under a temporary
SIGILL handler, with the `arch_prctl` path kept for hosts that reject the instruction) and the host
TLS base is found by the guest TCB's index instead of by `gettid`. Measured: `ParseResourcesFile`
13429 ms -> 6772 ms, throughput 1.10 M/s -> 2.5 M/s, 1 tid lookup in 9.9 M calls; the stop is
unchanged, so the phase's exit criteria are too. The one thing a faster boundary does not change is
where the boot dies: the frame loop still needs the startup regex question answered, and the
renderer still needs to exist before `sceVideoOutSubmitFlip` can be reached. At 2.5 M/s an import
costs ~0.4 us, which puts a frame's worth of HLE calls well inside a 16.6 ms budget on the runtime
side; the remaining unknowns for 60 fps are the renderer and the guest's own frame cost, neither of
which can be measured until a frame is submitted.

2026-12-06 (dk): the escape question is answered and the abort is cleared. Disassembling the shipped
image instead of inferring: the `\` dispatch (`0x828c30` -> table `0x8291c4` index 1) is `0x828f2f`,
which advances `_M_current`, re-classifies, and enters the handler `0x829490` at `0x829167`; the
grammar is the ECMAScript preset (`flags = 1` at `0x35651b`, mode word `0x08775dfb` written by the
guest at `0x82c0f7`), and the handler *does* have a literal-escape path, in its fallback `0x82bed0`:
it accepts the escaped character when `is(alnum, ch)` (`0x82bef2`, mask `0x232`) is false. The runtime
made that test true for a backslash because `_Getpctype` returned a BSD-numbered table, while the
guest's `ctype<wchar_t>` facet (`0x782c3e` stores it, `do_is` at `0x78266a` intersects it) speaks the
numbering `_Names` carries: alnum `0x232`, alpha `0x212`, upper `0x002`, lower `0x010`,
digit `0x020`, punct `0x008`. The table is rebuilt in that numbering. Measured: exit 134 with
`std::regex_error` -> exit 70, 38,075 `[game]` lines, the log reaching `InterfaceCommon_1080`, three
textures created and 0x40000-byte FIOS reads. The new wall is the guest's stack protector at
`0x3a287a` (frame rbp `0x207ffc40`); the phase's exit criteria are unchanged — a guest
`sceVideoOutSubmitFlip` with a decodable, non-uniform capture in `out/frames`.


2026-12-06 (dl): the canary question is closed, and it was an over-long HLE write. The guest's frame at
rbp 0x207ffc40 is the caller of `sceVideoOutGetFlipStatus`, which this runtime filled with 0x58 bytes
into a struct the guest placed at rbp-0x68 in a frame whose saved rbx is at rbp-0x20 (at most 0x48
bytes): the write covered the saved canary at rbp-0x28 and the epilogue's check at guest 0x3a2866
tripped. `P2_CANARY_WATCH` (new) attributed the storing thread and import; the fix writes the measured
0x38 bytes field by field. Two further defects were fixed generically on the way: signal handlers are
`P2_NO_STACK_PROTECTOR` (a handler entered with the guest FS saved one canary and compared another,
which turned reports into exit 134), and every guest TCB now owns a 64 KiB TLS pad so glibc's
negative-offset TLS writes made while FS holds a guest TCB cannot reach guest memory. Measured: three
runs of 40 s, exit 0, no `__stack_chk_fail`, no exit 134, no `std::regex_error`, 38,075 `[game]`
lines, `out/frames` still 0. The phase's exit criteria are unchanged — a guest `sceVideoOutSubmitFlip`
with a decodable, non-uniform capture in `out/frames` — and the gate is now named from the guest's own
strings: the main thread polls `libSceSystemService 656LMQSrg6U` (a system event receive; its handler
string is `SCE_SYSTEM_SERVICE_EVENT_SESSION_INVITATION`) and the display wait needs
`sceKernelWaitEqueue` (libkernel `fzyMKs9kim0`), neither implemented, and no command buffer has been
decoded, so the port has no completed flip to report.

2026-12-06 (dm): the display path is real and `out/frames` has frames. The (dl) reading of the flip
wait was backwards — guest `0x3a2858` is `cmp $2; jge`, so it waits *while* the int32 at
`status+0x30` (the reference layout's `gcQueueNum`) is at least 2 — and the presentation call this
executable actually makes is not `sceVideoOutSubmitFlip` (which it never imports) but
`sceGnmSubmitAndFlipCommandBuffers`, stub 417, whose nine arguments the wrapper at guest `0x68cf00`
builds for the call at `0x671ec2`. That import answered 0, so the guest believed it had presented
forever. This pass built a real event queue (create/delete/wait/trigger/user and file registration,
the guest's 0x20-byte `SceKernelEvent`, reference return codes), delivered `sceGnmSubmitDone`'s
completion to the queue `sceGnmAddEqEvent` registered, presented every submitted flip out of the
guest's own buffer as a PNG, read the seven-argument buffer attribute correctly (1920x1080, 7680-byte
rows), extended the import trampoline to hand exports the guest's rsp so seven-plus-argument calls can
be served (and corrected its unwind CFA with it), and implemented libScePosix `pthread_exit`.
Measured, two 40 s runs, exit 0, no `__stack_chk_fail`, no 134, no `std::regex_error`: 1,902 and 1,900
event-queue waits, every one woken by a completion, 1,903 and 1,901 flips presented, 16 PNGs each. The
frames are 1920x1080 with **0 non-black pixels**. (dn) then made the command stream itself readable:
the GPU addresses the guest submits resolve into the direct-memory pools it mapped (measured as the
pool's low 32 bits plus an offset that is constant across runs), every submitted DCB is decoded (1,899
and 1,909 buffers, 18,990 and 19,090 packets), and what they contain is 10-11 packets of
`IT_SET_CONTEXT_REG`/`IT_NOP` and **not one draw**. The phase's exit criterion is unchanged — a
decodable, non-uniform capture — and its gate has moved from "no address space" to "the guest does not
submit draws in this window".

**Next step.** Reach and execute the guest's draw path: the 40 s window submits 11-packet state-only DCBs with 0 draws, so rasterise the guest's own draws and shaders as soon as it emits them.

(dn) then had its central claim corrected by (do): the GNM exports it added were registered under
byte-reversed NIDs, so the shader setters, the markers, `DrawInitDefaultHardwareState` and
`InsertWaitFlipDone` were being answered by the unimplemented default while the guest called them
202,204 / 8,796 / 1,904 / 1,904 times in a 40 s run. With the NIDs corrected (table in
[MODULES.md](MODULES.md)), `_FSin` (440,031 calls) and `expf` implemented, both forms of a pool address
resolving, and a mutex-table use-after-destroy fixed, the measurement is: two consecutive 40 s runs with
1,892/1,892 and 1,907/1,907 waits woken, 1,893 and 1,908 flips presented at **57.6 and 58.0 flips/s**,
3,786 and 3,816 buffers decoded (236,148 and 238,884 packets), every address resolved, and still **0
draws** - the whole run's opcode mix is `IT_NOP` (205,252), `IT_WRITE_CONST_RAM` (16,460),
`IT_SET_CONTEXT_REG` (15,264) and one unknown `0x88` packet per frame. The `+0xbc` head is the block
`sceGnmDrawInitDefaultHardwareState` is meant to fill, which this runtime leaves zero and reports. One run
in three still stops after a single flip.

**Next step.** Trace the completion the loader's main thread awaits (scePthreadCondWait from guest 0x69f5eb, four job threads in sem_wait from 0x907e29) and implement the libSceAjm batch calls it waits on.

The draw-path gate moved again in (dp), and in the guest's favour: the "0 draws" of (dn)/(do) was the
walker, not the game. The walk stopped at the first zero dword with data behind it; those zeros are the
driver-reserved holes that `sceGnmSetPsShader`/`sceGnmSetVsShader` are supposed to fill, and behind them
the guest submits a full frame - 8 `IT_DRAW_INDEX_AUTO` draws per buffer, 194,825 and 197,296 draws in
two clean 40 s runs (1.5 M packets each, 0 unresolved). The setters now emit their real bind packets
(PS 39 dwords, VS 28), so the holes shrank to 4-32 bytes and the guest's own shader binaries resolve, with
GCN headers `0xBEEB03FF`. GPU addresses are now resolved with the modular 32-bit wrap the engine uses, so
no run since has had an unresolvable buffer. libSceAjm is implemented as far as this runtime can honestly
go (lifecycle, batch chunk marshalling, batch ids, real error codes, no codec). Five runs: two clean at
56.7 and 57.3 flips/s, two that stop after one flip, one exit 134 from the runtime canary. The phase's
exit criterion is unchanged - a decoded, non-uniform capture whose pixels come from guest draws - and its
gate is now "execute the draws", not "find them".

**Next step.** Execute the guest's draws: decode one DRAW_INDEX_AUTO's vertex/index setup and run the resolved VS/PS binaries on the guest CPU, and close the one-flip stall.

2026-12-07 (dx): the flip collapse is fixed, and it was a runtime defect rather than a guest race. The
guest's event-drain loop (`0x4039df90`) is bounded by the first int of the record
`sceSystemServiceGetStatus` (index 193, `0xACFA3AB55F03F5B3`) writes; the export was unimplemented, so
it answered 0 and left the record holding stale stack, and only when that value was positive did the
guest spin `sceSystemServiceReceiveEvent` 48.6 M times with a stale event struct - the one-run-in-three
0.1/s collapse (dw). The record is now written (`event_num` 0, not overlaid, not in background, normal
CPU mode), the mode it selects is foreground, and the loop is never entered. Measured: twelve
consecutive 20 s runs, six of them with `P2_GPU_XFORM=1`, all exit 0 with 16 frames and
53.9-54.8 flips/s, against one collapsed run in four before the change. The phase's exit criterion is
unchanged - a decoded, non-uniform capture whose pixels come from guest draws - and its gate is now
only the binding wall: the composition draw's constants come from SMRD offsets this runtime cannot yet
map, and its T# names a surface nothing renders into.

2026-12-07 (dy): the user-data mapping is established from the programs' own bytes. The vertex
program at `SH 0x48` is a trampoline (`S_SWAPPC_B64 s[0:1], s[0:1]`), so `SH 0x4c:4d` is the vertex
program's body address, not a descriptor table; the body returns with `S_SETPC_B64`; the vertex
program's `S_BUFFER_LOAD_DWORDX4` offset field is a dword index (only then do the four loads tile the
16-dword matrix the (dr) transform verified). The composition pixel program's own `IMAGE_SAMPLE`
names its resource in four-SGPR units: `srsrc` 1 -> `s4..s7` = `SH 0x10..0x13` and `ssamp` 3 ->
`s12..s15` = `SH 0x18..0x1b`, which is exactly what the guest's `SET_SH_REG 0x010`/`0x018` packets
write before the draw. `P2_GPU_SHADE=1` decodes that T# (`0x1641bf80`, 1920x1080, `8_8_8_8`), picks
the 256-byte-unit reading (`base<<8`) because that word is the `CB_COLOR0_BASE` the frame's own draws
named, samples it at all 2,073,600 pixel centres of the draw's quad and writes the program's
arithmetic result to the draw's target. Measured: 2,073,600 samples, **0 non-black texels and 0
non-black composed pixels**, for three reasons the run states: the surface is never painted (only
draw #1 reaches the raster stage), every draw's colour attribute is `ff000000`, and the composition's
four scales come from SGPRs the guest never writes. Nothing was invented to fill the frame.

2026-12-07 (dz): every draw now executes into its own colour target and resolves its own constants,
and the guest's own stream is measured to be black. Draws after the first had stopped because the
constant window `SH 0x54` declares 16 records on draw #1 and 4 on every later draw while both bases
hold the same full-screen ortho; the matrix is now the first 16 dwords at that base whatever the
record count, which reconciles the two windows instead of treating them as alternatives. Routing is
the guest's `CB_COLOR0_BASE`, not the draw's ordinal, so each draw paints the target it names and
reports a readback. The composition's four multiplies are the sampled texel times the interpolated
PARAM0 (the SGPR reading names s2..s5, which the engine writes as descriptors and zeros and which the
solid program cannot even address: its `SPI_SHADER_PGM_RSRC2_PS` declares two user SGPRs). Measured
over 40 s: 134,359 draws, two vertex streams, one colour dword `ff000000`, ~90 full-screen draws per
frame into ~45 colour targets, 55.6 flips/s, and every sampled texel zero - the engine clears and
presents without ever submitting its content pass.

2026-12-07 (ea): the "guest only clears" reading is re-derived from the guest's own command bytes
with a reader that shares no code with the driver (`tools/gpu_perdraw.py`). Per-draw state does
differ there - `CB_COLOR0_BASE` changes on every draw and the `SH 0x54` constant V# moves from 16
records to 4 - and over 1190 draws there are 16 distinct states, so nothing is stale; the state
that does differ is a clear/copy cycle over four full-screen quads whose only colour is
`ff000000`. `SH 0x0c..0x0f` are zeros in the guest's own `SET_SH_REG` payloads. The frame cap hid
nothing: 185 frames captured with `P2_FRAME_DUMP=260`, frame 184 included, all 0 non-black.

2026-12-07 (ee): the loader's state is read, not inferred. Only HttpTransactionThread's body returns
during a run; DecompressionThreadProc (0x624b40) and FinishLoadThreadProc (0x178db0) never return and
never sit in an HLE wait, and the decompression context reports an **empty queue** (`flag ctx+0x40 =
0`, `stop byte ctx+0x60 = 0`). A 240 s run: **483 reads, 322.0 MB of 2,313.4 MB (13.92 %), 15.4 s at
31.35 reads/s and 20.90 MB/s, final read at 0x73422000**, then no file call - the same 483 reads in
five runs. No op is pending, no Fios call errors, and the guest only ever opens
`/app0/game_data/main.rsb` (six opens, one GetSize, never ExistsSync, never another path), so the
virtual filesystem is not failing a lookup: the next resource group is never requested. The group
names the finish stage walks (`InterfaceCommon`, `Fonts`, `TitleScreen`, `GameObjects`, `BOARD`, ...)
are beside its name in the image. Flips continue at ~60/s, all clears.

### 2026-12-07 (ef) — the tree compiles again; the boot is unchanged

The GPU translation core under `gpu/` did not compile (130 errors, 72 warnings), so no check that
touches the repository could be trusted. The pass repaired the API drift rather than suppressing
it: the translator now reads cached type ids through `SpirvBuilder::types()`, the 24 missing
builder operators carry their real SPIR-V opcodes, `PipelineState` is named as the top-level type,
the renderer declares the descriptor objects it uses, image uploads use a staging buffer, and the
strict-aliasing casts are `std::bit_cast`. Measured: build exit 0 with **0 warnings**, `ctest`
**4/4**, and `p2boot --timeout 20` exits 0 with 669 flips at 53.4/s, 46,262 draws decoded and 0
unresolvable, every one of 16 frames still 0 non-black pixels. No phase advances: M3's blocker is
unchanged. The SPIR-V builder's section order is still unvalidated and is now stated as a gap in
`GPU_IMPLEMENTATION_STATUS.md`.

### 2026-12-07 (eg) — the loader was never stalled; the issuer is idle with no request

The premise of (ee) is corrected from the same run with the cap lifted. `P2_GAME_LOG=40000` shows
**33 distinct groups** started (including `TitleScreen_1080`, `InterfaceMainMenu_1080`,
`Fonts_1080`, `Animations_Common` and `__MANIFESTGROUP__`); the 400-line default had hidden the tail
of the load. A one-shot trap at guest `0x5eeb98` (`P2_ISSUER_PROBE=1`) records the issuer object and
the timeout report dumps it: error 0, fh 1, op 2, offset `0x1f82000`, size **0**, busy 482. The
offset is exactly the end of the last group read (`0x8d0000 + 0x16b2000`) and size 0 means **no
request is outstanding**. Measured: exit 0, 626 flips at 52.8/s, 21,204,932 HLE calls, 483 reads /
321,990,656 bytes (13.92 %), largest read end `0x89e43000` (the file size), 16 frames all 0
non-black. 13.92 % is the title screen's working set; more reads need the game to leave the loading
screen, which it never does because it never calls `scePadOpen`. Raising the paint budget to a whole
frame (`P2_GPU_PAINT_MAX=128`) still composites black — zero scales, every vertex colour
`ff000000`. The wall is the post-load flow and the GPU content path.

**Next step.** Trace the title-screen/composite state that precedes `scePadOpen` (no attempt is
made, success or failure) and make the composition stage use the guest's real interpolants and
scales. The printf/puts family is not the route: no such export appears in this guest's import
traffic (docs/MODULES.md).

### 2026-12-07 (eh) — a presented frame carries non-black pixels

The GPU content path draws. Two runtime bugs were found from the guest's own draw data, not from
assumption: the GPU address shift drops the `0x7f` mapping tag (`0x7fcc71bf8000 >> 8 = 0xcc71bf80`,
which shifts back to an address nothing wrote), and every full-screen draw is submitted with **two
instances** whose records are `ff000000` (instance 0, z=0) and `ffffffff` (instance 1, z=0.5) — the
runtime painted instance 0 only, the black clear. `xf_resolve_gcn()` restores the tag and the solid
stage paints both instances, interpolating per-vertex colour.

Measured: exit 0; 17,199,234 import calls, 0 syscalls; 406 buffers, 92,392 packets, 7,689 draws;
**202 flips at 4.1/s, 202 frames written, 101 frames at 2,073,600 non-black pixels**; 482 reads /
132,308,992 bytes (5.72 %) with the highest read end at the file's last byte (`0x89e43000`). The
default boot is unchanged at 52.9 flips/s; the 4.1/s is the software paint of this measurement run.

The frame is a white rectangle, not the title screen: the pixel program's `IMAGE_SAMPLE` is decoded
(T# at `SH 0x10`, S# at `SH 0x18`) but the surfaces it samples hold the solid fill. Texture
correctness is still zero, and the guest still never calls `scePadOpen`.

**Next step.** Decode the guest's `8_8_8_8` T# texels so the composition samples real texture data
instead of the solid fill.

### 2026-12-07 (ei) — the missing bytes are the texture upload, not the texel decode

`P2_GPU_MEMSCAN=1` scans every direct-memory pool page by page. Measured in a 70 s gated run: the
2 GB GPU pool is **4 of 512,000 pages non-zero** at the first composed frame (261 of 512,000, 0.05 %,
in a run scanned after ~150 frames — about 1 MB, the frame's command buffers and vertex records),
while the guest arena is 3,254 of 5,449 pages non-zero (59.72 %). The engine's decompressed resources
are in the heap; the textures they should become are not in GPU memory.

The load itself does finish its groups and then stops logging after two
`Image dimensions or flags changed on an optimized image` warnings; the last Fios calls are Wwise
bank opens (backtrace through `0x406b479a`/`0x407016a8`), and a 120 s run prints the same last line as
a 20 s one. `scePadOpen` is still never called.

2026-12-07 (ej): the empty pool is downstream of an empty scene, not of a broken upload. Every draw the
guest submits is a full-screen pass — 14,275 `IT_DRAW_INDEX_AUTO` over 752 command buffers, all 4 or 6
vertices, five with `T# = 0` and the rest sampling one cleared 1920x1080 target — and the opcode
histogram holds no batch packet that could be hiding sprites. `[shade]` draw #47 samples 2,073,600 pixel
centres and finds 0 non-black texels on a surface holding 0 non-black pixels. The GPU layer's blocker is
therefore the engine's own loading state machine: it stops mid-`Animations_Common`, every worker is idle
at the timeout, and the main thread only renders clears. Two genuine HLE gaps were implemented while
proving it (`strtok`, `exp2f`) and the stop point is unchanged by them.

**Next step.** Name the loading state machine's completion flag and the task that must set it: the
workers' wait sites are measured (four `sem_wait` at guest `0x907e29`, the 1 ms job poller at `0x64043a`,
`scePthreadCondWait` at `0x69f5eb`, event flags at `0x6b93d0`/`0x7016bf`). Texture decode is not the
frontier: there are no texels in GPU memory because nothing samples a texture.

### 2026-12-07 (ek) — the load completes; the obstacle is the next screen

The (ej) blocker above is **superseded**: the engine's loading state machine does complete. Its
liveness evidence was a wrong test — `pthread_kill(t, 0)` answers 0 for a guest thread that exited
without being joined, so the exit report called a finished worker ALIVE. With each thread's own tid
recorded and `/proc/self/task/<tid>` consulted, the same 70 s run prints `FinishLoadThreadProc GONE`
while `DecompressionThreadProc`, the `AK::*` workers, `CheckCallbackThread` and the two unnamed
`0x6403a0`/`0x642e70` threads stay in their measured waits and the main thread is inside
`sceGnmSetPsShader` from guest `0x6797d5`.

The finish thread's body (`0x178db0`) has exactly one failure exit (`Group %s failed to load`, string
`0x950a41`) — absent from every run — and a success tail that fetches the app's resource manager and one
named record, then writes `app+0x6ee = 0x0101` and `app+0xb8d = 0`. It exits through the guest's own
`scePthreadExit`, which is why `P2_THREAD_TRACE` never printed a `body returned` line for it.

So the GPU layer's blocker moves one stage later: after loading, the app's next screen submits no batch
(356,059 draws in 70 s, all 4/6-vertex full-screen passes; `[shade]` draw #47: 2,073,600 pixels sampled,
0 non-black; pool 3: 4 of 512,000 pages) and `scePadOpen` is never called.

**Next step.** Name what the app installs after `app+0x6ee = 0x0101` and `app+0xb8d = 0`: the loader is
complete, so the empty scene is the next screen's, and its creation runs through `0x46f710`.

### 2026-12-07 (el) — the app is not waiting, and the frame path is named

`P2_APP_STATE=1` reads the app object through the guest global `0xca8330` and prints the bytes
`DoUpdateFrames` (`0x39ea30`) tests. 25 samples of a 40 s run show two states only: `mode(0x668)=0`,
`step(0x634)=3`, `frames(0x638)=1`, `quit=shutdown=0`, `vso(0x1e4)=0`, `wait(0x5f8)=16.667`, with
`loaded(0x6ee)=0`, `b8d=1` before the load and `loaded=1`, `loadedB(0x6ef)=1`, `b8d=0` after it — the
finish-load tail's write, observed at ~14 s.

So the app's hold branch is never taken (`0x668` stays 0) and the frame path is `main 0x364510 →
0x19b100 → Run (slot 0x170) = 0x39d8b0 → slot 0x28 = DoUpdateFrames → limiter 0x39e310 → present
0x3a1dc0`. The two dominant unanswered imports are now identified by call site and argument shape
(`libScePosix 0x95493ac2b197c8cc`, a `recvfrom`-shaped socket receive from the 1 ms poller at
`0x6403a0`; `libSceNpManager 0xdd997c05e3d387d6`), and neither is on the render path. The picture is
unchanged: 131,052 draws in 40 s, all 4/6-vertex; pool 3 5 of 512,000; shade draw #47 0 non-black.

**Next step.** Reconcile `app+0x638` staying at 1 (incremented on every `DoUpdateFrames` entry) with
1,349 presented flips: that names the path that presents and the path that should queue content.

### 2026-12-07 (em) — the submitted frame is one quad; the texture create is the frontier

`xf_tally` now buckets every draw's first vertex, which separates the two meanings of a 4/6-vertex draw:
**8,000 of 8,000 tallied draws share `(0.000, 0.000)`**, one colour dword `ff000000`, two attribute tables
(`ff9f8000`, `fe3f0000`). The engine submits the same full-screen quad about ninety times per frame into
about forty-five targets — a render graph with exactly one blank layer, not sprites sampling empty textures.

All 191 submits of a 12 s run (`P2_GNM_LOG=1`) come from a single guest site, `sceGnmSubmitAndFlip` from
guest `0x671ec7` (command-queue builder `0x671e20`, queue object at `+0x2130`), so nothing is lost between
the frame builder and the GPU. Pool 3 holds only that quad's attribute tables, i.e. no image ever becomes a
GPU texture; that is why every pass samples zeros.

**Next step.** Follow the texture create (`0x83b390`, reached from `Image::SetImage` at `0x83d4b2` through
the texture manager's slot `0x288`) to the GPU-heap allocation and report the first image's address and size.

### 2026-12-07 (en) — the loader's second file interface is real; the draw list is a multi-resolution chain

The engine does not only read through Fios. After the last `sceFiosFHRead` on `main.rsb` it reopens the
same bundle through `libkernel` and continues the load with `sceKernelOpen` → `sceKernelLseek(0x88eab000)`
→ `sceKernelRead` (measured by `P2_IMPORT_ARGS`, guest `0x9136d9`/`0x91370d`/`0x913840`). All four
exports were unimplemented, so the open answered 0, the seek answered 0 and the read answered **0 bytes —
EOF 17 MiB before the end of the 2.3 GiB bundle**. They are implemented now (a slot table whose guest fd
is `slot + 3`, the `/app0` mount, reads straight into guest memory, `-(errno)` on failure) and measured:
285 reads / 33,494,904 bytes in 20 s; 27,431,520 bytes over 15 distinct offsets in 25 s, largest
`0x89560c68`, 370 MB past any Fios read. `sceKernelGettimeofday`, `internal_atan2f` and
`sceSystemServiceHideSplashScreen` are served too (`271 → 277` exports), and `p2_hle_guest_pointer` no
longer accepts a wrapped range as guest memory — a fault this pass found in its own argument probe.

The GPU reading moves as well, and one earlier conclusion is withdrawn: pool 3's `5 / 512,000` zero
pages cannot show that no texture is created (an opaque-black surface is byte-identical to untouched
memory, and every draw here writes `ff000000`), and the draw list is not ~90 identical full-screen
passes — each draw carries its own ortho (`1/960,-1/540` for 1920x1080, `1/128,-1/128` for 256x256), so
the frame is a fixed multi-resolution post-process chain over an empty scene. The frame loop is measured
end to end (`Run` slot `0x28` = `0x4039ea30`, per-frame system- and display-event drains, the user-event
poll, the limiter `0x39e310`, the presenter `0x39e800`), which closes (el)'s "frames stays at 1"
contradiction: `step` is a four-beat handshake inside one frame.

The phase's exit criterion is unchanged — a decoded, non-uniform capture whose pixels come from guest
draws — and its gate is now "which pass of the graph should be drawing the scene", not "does a texture
exist".

### 2026-12-07 (ep) — the frame is a measured pass chain; the composition multiplies by a black attribute

The frame is now read as an ordered list of passes rather than a draw count (`P2_GPU_PASSES=1`): one
presented frame of the loading animation is a 1/128 clear stage into 256x256 targets, **36 content
draws** that sample a 4096x4096 atlas, and one 1/960 composition into the presentation surface that
samples the previous frame's 1920x1080 target. The content is real: the atlas holds **9,470,688
non-black texels**, and the pixel stage turns them into 1.1-4.2 M non-black pixels in the offscreen
targets. The (ei) claim that nothing is ever uploaded described the runtime before the (en) file
interface fix and is withdrawn.

What still keeps the presented buffer black is the composition's own arithmetic: it is
`texel x PARAM0`, PARAM0 is the interpolated vertex colour, and this runtime reads it from the
position record's `+16` word (`ff000000`). The vertex program exports EXP 32 from `v12..v15` and
never writes those registers, so on hardware a fetch shader supplies them. Measured on the exact
draw that writes the presented buffer: 1,431,865 non-black texels sampled, **0 composed**.

Two decoding defects were fixed on the way, both of which had produced plausible pictures that were
not the guest's: the draw's second payload word is `VGT_DRAW_INITIATOR`, not an instance count, so
the "second instance" quad the paint stage fetched from the bytes behind the vertex records was
fabricated and is now deleted (the instance count comes from `VGT_NUM_INSTANCES`, which this engine
leaves at 0); and `P2_GPU_PAINT_AFTER` was inert, so every measured frame was a clear. The two
"Image dimensions or flags changed" warnings are the engine's own reuse policy for an optimized
image it already holds (`Image::SetImage` 0x83d4b2 logs at 0x96b7f4 and skips the create at
0x83d51d); the run continues normally after them and no thread is blocked in an import.

The phase's exit criterion is unchanged: a decoded, non-uniform capture whose pixels come from
guest draws. The remaining step to it is the fetch shader, not the decoder, the targets or the file
system.

### 2026-12-07 (eq) — ATRAC9 decodes: the guest's own .at9 payloads become PCM

The guest registers AJM codec 1 (ATRAC9), creates 17 instances and drives 251 batches per 20 s. The
job model was ported from Ryty (GPL-2.0, `third_party/refs/Ryty/.../libSceAjm.native/src/Ajm.cpp`;
provenance in `third_party/refs/Ryty/PROVENANCE-symphony.md`) and the decoder is the vendored
LibAtrac9 (MIT, `third_party/libatrac9`), so module registration now answers `OK` and each run job
decodes: superframes only when wholly present, frames walked by the decoder's own sizes, RIFF/WAVE
headers skipped to the `data` payload, gapless skip/total applied, PCM emitted into the guest's
output run buffers and the sideband written in Ryty's order (status, stream, format, gapless,
multiple frames).

Measured: 45 s run exits 0 with **36,866 frames / 35,143,680 bytes of PCM / 23,064,563 non-zero**
(196.6 s of 48 kHz audio) and **234,257 draws at 58.1 flips/s, 0 unresolvable** — no regression
against (ep)'s 234,164 draws at 57.8 flips/s. `ctest` 4/4. The presented surface is still black; the
next step is unchanged in kind and now named in the bootlog: resolve the pixel program's own
`S_LOAD_DWORD*` constants so its `PARAM0` is the colour it reads, then re-measure
composed pixels.

### 2026-12-07 (er) — the long-run crash is the decoder's band-extension table, and the composition is a passthrough

A 120 s gated run exited 139 in `ApplyBandExtension+0x160`, reached from
`sceAjmBatchStartBuffer`: `BexGroupInfo` has 8 entries (units 13..20) but `BandToQuantUnitCount`
yields units up to 30, so a frame that enables band extension above unit 20 read past the array. Two
bounds guards in the vendored decoder plus a superframe-sized buffer bound in the AJM run remove it:
the same command now exits 0 with 586,393 draws at 35.0 flips/s, 0 unresolvable, and 163,842 frames
(159 MB of PCM) decoded.

The same run names the next blocker, and it is not a texture. The pixel program at the composition
draws is a passthrough — four `V_INTERP` from `attr0`, a pack, `EXP` to MRT0 — and the fetch stage
supplies `ff000000` for the colour dword of all 339,500 tallied draws with the first vertex at
`(0,0)`. The frame is black because the vertex colour is black.

### 2026-12-07 (es) — the composition samples with the guest's UVs; the paint window is what is left

A pixel program's second dword is its length in dwords, header included, and the decoder was not
reading it: for the 7-dword present program it walked into the next program and reported instructions
that program does not contain. `xf_ps_decode` now bounds the walk, and the present program decodes as
a sampler whose coordinates are attribute 1 — exactly the UVs `(0,0)…(1,1)` in the guest's 32-byte
vertex records. The composition then composes **466,758-546,413 non-black pixels** into a 1920x1080
target where (er) measured 0, and the runtime reports "the guest's own program left colour in the
presented buffer".

What is left is ordering, not decoding: the flips read `0x…23f0000`/`0x…39f8000` while the
compositions write `0x…0890000`/`0x…1bf8000`, and the one draw that wrote a flip buffer sampled its
source at a moment that source held 0 non-black texels. References added this pass: Kyty (MIT) and
fpPS4 (LGPL-2.1), as trees only, with provenance files.

### 2026-12-07 (et) — a program's length is in 8-byte units; the flip buffer is a mapping question

The (es) length bound was off by two: the word counts 8-byte units, so `15` means 120 bytes and the
sampler's `S_ENDPGM` sits at +0x74. With the corrected bound the interpreter sees the sample consumed
by four `V_MUL_F32` (was 0 for the same program), and the paint window — now a three-flip frame
window with a one-flip lead-in — composes 680,694-2,069,760 non-black pixels into the frame target
from a source holding 2,206,251. The flip buffers stay 0, and the measured cause is now a mapping
question rather than a shader one: the draw that writes flip buffer `0x…f160000` samples 673,875
non-black texels and composes 0, while 303 other draws claim to have left colour "in the presented
buffer" — two different addresses for the same thing. `third_party/refs/uplift` (MIT, Orbis kernel
HLE) was added for the syscall layer.

### 2026-12-07 (ex) — the flipped buffer holds the composed frame

The present path is reconciled end to end: registration, flip index and the draws' `CB_COLOR0_BASE`
all name the same two surfaces, so (et)'s "two addresses" reading is withdrawn. The present program
samples the composed surface and multiplies it by an interpolated attribute that the guest's own
vertex records hold as opaque black; the runtime therefore exports the sampled texel, and the flipped
buffer now measures 653,161-673,563 non-black pixels with 229,768 distinct colours (top value 0.11%
of samples). The multiply operand and VOP2 opcode 47 (`5e020501`, `5e000103`) remain unresolved and
are the next step.

### 2026-12-07 (ff) — the flip measurement holds up under a second instrument

The counter (ex) used for "distinct colours" only remembered eight values, so its figure was an
artefact; it is superseded. With an exact count the flipped buffer holds 830,269 non-black pixels of
2,073,600 and 14,221 distinct colour dwords, and decoding the written PNG independently gives 3,959
distinct colours over a 1-in-7 grid (39.8% non-black, top value 60.2%) — a composed picture, not a
constant. The present program's multiply operand (and VOP2 opcode 47) is still the open question.

### 2026-12-07 (gg) — opcode 47 decoded, the present copy runs the program's arithmetic

VOP2 opcode 47 is `V_CVT_PKRTZ_F16_F32`, cross-checked against the vendored shadPS4 table
(`opcodes.h:261`, field layout in `decode.cpp`), and the decoder's `EXP` control was wrong: `compr`
is one bit, so the present program's export is a two-register packed one, not a four-register one.
Read as the VGPRs the sample writes, the four multiplies and the two packs close the program's own
registers (a hazard-free chain whose products the packs export); read as SGPRs they multiply by
descriptor words. The composition now applies that arithmetic (texel × interpolated attribute, f16
round-toward-zero, packed) in place of the provisional texel passthrough, which is removed. Measured
on a gated dump: source surface 2,059,771 non-black texels, registered buffer 2,058,481 non-black
pixels with 34,377 distinct colour dwords and a 5.7% top value; both ping-pong buffers dumped. What
this does **not** establish is which attribute the multiply names — 86.7% of the frame is one
saturated colour, so the parameter→slot mapping, not the opcode, is the next thing to verify.

### 2026-12-07 (hh) — the multiply's operand is the vertex program's export, not a slot

The pixel program multiplies by **pixel parameter 0**, and a parameter's value is the vertex
program's `EXP` target 12 — verified by dumping that draw's vertex program and its body (a vertex
fetcher reading the descriptor table at SGPR 2:3 = `SH 0x4e/0x4f`). The guest's vertex memory gives
positions, UVs and an opaque-black colour at all four vertices, with addresses; no colour constant
exists in the captured state (`SH 0x50..0x53` and `SH 0x6c..0x6f` zero at 40/40 scanout draws).
The runtime therefore stops composing from a guessed attribute and leaves the flip buffer unwritten
rather than presenting a fabricated frame: three consecutive gated runs, exit 0, 0 frames dumped,
486/481/557 draws reporting unwritten pixels. (gg)'s composed frames and its 86.7% one-colour PNG
are withdrawn. The next step is executing the present draw's vertex program so the parameter is the
guest's own value.

### 2026-12-07 (ii) — parameter 0 is executed, not assumed; the surfaces are alpha-only

The vertex program is now executed. `xf_vs_param0` decodes the body's three `MUBUF` loads with the
vendored field map, fetches through this runtime's own descriptor table and addresses, walks the
`V_MUL_F32`/`V_MAC_F32` chain with `dst = src0 OP vsrc1`, and stops at `EXP` target 12, printing per
vertex the fetch address, the fetched dwords, every chain result and the exported components. The
result exposes the program's own shape: the chain reads `v0..v3` and no instruction in the captured
body writes them (the fetches write `v4`, `v8`, `v12`), so the export is `(i*x, y*y, 0, 0)` with the
`IDXEN` index in `v0` — a spatial pair, not a colour. (hh)'s "the runtime does not execute it" is
superseded; its withdrawal of the slot-0 mapping stands.

The composition now writes `texel x param0` on every gated run, and the dump is reproducible: the
paint window is bounded by painted draw count (`P2_GPU_PAINT_FROM`, `P2_GPU_PAINT_DRAWS`) and the
measurement is taken from the composition (`P2_FRAME_COMPOSE`, `P2_FRAME_AT`,
`p2_vo_dump_composition`). Three consecutive runs exit 0 and are identical at draw #4830:
registered buffer 2,073,600 px, **1 distinct colour `00000000` (100.0%)**, 0 non-black; the source
surface it samples 2,073,600 px, **256 distinct values, top `ff000000` 43.5%, 0 non-black** — every
RGB channel zero while alpha varies. So the composition is honest and empty for a measured reason:
the surface the present program samples carries no colour. Next: make the raster path write RGB into
the surfaces the present samples.

### 2026-12-07 (ij) — the content programs are executed and export black

The blit draws that fill the surface the present copy samples bind a pixel program with no
`IMAGE_SAMPLE`. Two defects hid what it does: the program walk stopped one dword before the final
`EXP` (the length counts code without the header, and an `EXP` is two dwords), and the stage
returned before executing anything that did not sample, leaving `xf_raster_draw`'s interpretation
of the vertex-colour attribute as the only writer. Both are fixed: the packs and the compressed
`EXP` are evaluated from the guest's own user data into the draw's own target, the vertex-colour
raster is a fallback that never overwrites a program's output, and the vertex stage runs its own
interpreter for every shaded draw. Measured: every one of 327 solid-export draws in 60 s exports
`00000000` from zero SGPRs, so the frame is black because the guest's program says so — and three
gated runs at draw #4835 are identical (buffer and source: 1 distinct colour, 0 non-black). (ii)'s
"alpha-only source surface" reading is withdrawn as the raster stage's own interpolation. Next:
find the draws whose pixel program actually samples a texture.

### 2026-12-07 (ik) — the content program runs, and the flip still loses its colour

The pixel stage now executes what the guest's content program actually is: three single-channel
samples whose descriptors it computes itself with `S_LOAD_DWORDX8` from the constant-buffer pointer
in its user data, a `V_MOV/V_MUL/V_MAC` chain over those samples and the constants beside them, and
a compressed `EXP`. The whole run was classified without painting (three pixel programs; 137,783 of
225,000 draws sample a texture; program 3 from draw #11 is the content one), which also shows that
the frame measured in (ij) was a present copy of a cleared surface — a black boot phase, not the
frame that carries colour. With the paint budget lifted, a surface the present copy reads measured
**219,692 distinct colours and 1,301,460 non-black pixels** where (ij) measured one colour and zero.
The registered flip buffer is still flat: the composition does not read the texel it sampled (the
same flat value appears when the source measured entirely black). Reproducibility is also still
open — the dump fires on the first composition after `P2_FRAME_AT`, whose painted content depends on
guest thread scheduling — so no frame from this path is reported as reproducible yet. Next: make the
present composition read its sampled texel.

### 2026-12-07 (il) — the presented export is attribute-built, and its attributes are wrong

The presented program's bytes settle the constant-export question: its export is `s1`, `s3·attr0.y`,
`s3` and `s5·attr0.w` packed to f16 — user-data SGPRs and interpolated attributes, with the sampled
texel overwritten before the packs read the registers it landed in. A flat export is therefore the
program's own shape, not a composition that failed to read its sample, and the last pass's diagnosis
is withdrawn. The pass also fixed VOP2's operand width (eight-bit `src0`, inline constants 240-247),
which is what had turned those multiplies into constants, and added per-pixel attribution at the
presented draw. That attribution shows the next defect directly: the interpolated UV is `(0.5, 0.5)`
at pixel (0,0) and `(0.48291, 1079)` at (0,540), so the sample is taken at one fixed point of the
surface no matter where the quad is — no colour can reach the flip until the fetched attributes and
their interpolation are the guest's. Next: reproduce the interpolated attribute chain.

### 2026-12-07 (im) — the coordinate chain is the guest's now; the flip's writer is still missing

`SPI_PS_INPUT_CNTL` is the mapping from an interpolation parameter to a vertex attribute slot, and
reading `V_INTERP`'s attr field as if it were that slot is what put the fixed `(0.5, 0.5)`/`1079`
coordinate into the sample. With the guest's own control register consulted, the presented draw
samples `(0.000260417, 0.000462963)` at pixel (0,0) and reads a real texel `(1 1 0 0)` from a surface
holding 185,131 distinct colours. The measurement of the flip buffer is now taken at the flip
(`P2_FLIP_AT`/`P2_FLIP_EVERY`) rather than from this runtime's composition, and the presented program
— whose export is built from `s1`/`s3` and never from its sample, proved by its own dataflow — is no
longer composed over the registered surface. Every sampled flip still measures one colour, so the
missing piece is now precisely named: the copy that carries the offscreen surface into the buffer the
guest flips. Next: wire that copy.

### 2026-12-07 (in) — the flipped surface has no sample-carrying painter

Attribution over a whole run (`P2_GPU_TARGETS=1`) settles the question the last passes kept asking:
only two pixel programs ever target a buffer that is registered with `sceVideoOutSubmitFlip`, a fill
with no sample and the present copy whose export discards its sample. The 185,131-colour surface is
never a colour target; it only appears as the `T#` the present copy samples. The flip measurement is
taken at the flip itself and is bit-identical across three consecutive runs (one colour `ff000000`,
0 non-black), so the zero-colour result is reproducible rather than an artefact of the dump. The same
evidence also shows the fill's own export is not a colour: its packs read `s2`/`s4`, which hold texture
descriptor words at the draw, and produce `inf`. Next: fix that export so the fill's colour is the
guest's, which is the precondition for attributing the flipped surface's value to a guest constant.

### 2026-12-07 (io) — the export operands are the ISA's, and the buffer's value is the guest's

The export-operand bug was one bug, not two: VOP1/VOP2 encode src0 in nine bits (SGPR 0..255, VGPR
256..511, inline constant 512+), and reading it as eight bits mapped every vector operand onto the
scalar file, so both pixel programs multiplied and packed texture-descriptor words. With the code
space implemented once for the pixel interpreter, the dataflow test and the vertex interpreter, the
present copy's export carries its sampled texel and composition runs (2,073,600 px per draw). The
buffer is still a single colour, and the reason is now a guest operand, not a decode error: the copy
quad's colour attribute bytes are `ff000000` (opaque black), so texel x tint is zero, and the sampled
source surface is black in these frames. Next: find the colour the guest intends that tint to be.

### 2026-12-07 (ip) — the sampled surfaces are empty, and this runtime is why

A differential measurement settles the sampler question: the surface each present copy's T# names is
two million zero words in guest memory, one distinct value, at five coordinates and at every present
draw of the presenting span. The pixel sampler therefore reads correctly what is there. The colour the
flip buffers measured (185,131 distinct values) exists only because composition writes the registered
buffers directly; no draw writes the guest's own colour targets, so the offscreen surfaces the guest
samples stay zero and the guest's next-frame sample is black. The copy quad's tint is likewise traced
to the guest's own bytes (`ff000000` at record+16). Next: give each draw its own guest CB target.

### 2026-12-07 (iq) — the control says no surface holds colour, and why

Running the pixel sampler over the registered flip buffers in the same process, at the same five
coordinates and with the pointer's provenance printed, returns one distinct word `00000000` on both
buffers; the pointer those buffers live at resolves through the guest resolver, so they are
guest-visible memory rather than a private host surface. The earlier 185,131-colour reading is
therefore withdrawn as a runtime artefact of the pre-(io) fill path. The value the flip measures is
accounted for by the guest's own operands: the binds are the fill program whose export is
`pack16(v4, v4)` and `v4` is PARAM0, the copy quad's colour attribute, `ff000000` in the guest's
vertex record. Next: per-pixel evaluation of that export and honouring CB_COLOR0_SIZE/INFO.

### 2026-12-07 (ir) — the pixel program's export is now the guest's own per-pixel arithmetic

The fill's export was evaluated from scalars only, so its `pack16(v4, v4)` packed a register the
program's `V_INTERP` chain was supposed to fill. The pixel interpreter now takes those interpolated
parameters per pixel and the raster writes each covered pixel with the program's own export at the
draw's own `CB_COLOR0` pitch, producing real channel values (`ff008080`, `ff0080ff`) into registered
buffer 0 and the frame's offscreen targets. The flipped buffer still measures a single word; the
frame's later writes determine it, and attributing that final writer is the next measurement.

### 2026-12-07 (is) — the flipped buffer's last writer is named

Write-order attribution now names every draw that stores into a registered flip buffer. Draw #88
stores the guest's own per-pixel export (`ff008080` at (0,0), 2,073,600 pixels, pitch 7680 from
`CB_COLOR0_SIZE`), and draw #170's composition then overwrites the same buffer with zero, because the
surface that present copy's T# names is two million zero words. The flip therefore measures one word
and the attribution explains it from the guest's own operands. Next: give the present copy's
composition a sampled surface that holds content.

### 2026-12-07 (it) — the flipped target is Display2DThin, so the linear write is withdrawn

The late writer is the guest's own present copy (program handle from SH 0x08, target from the guest's
CB state), not port machinery. Decoding the bound registers with the reference's own field layout shows
`CB_COLOR0_ATTRIB 0x0000014a` -> tile_mode_index 10 (Display2DThin) and `CB_COLOR0_INFO 0x00028828` ->
dfmt 10 UNORM with comp_swap 2, at pitch 1920 and height 1088. The previous pass wrote that surface
with a linear 1920 pitch, which is the wrong layout for a tiled allocation; that reading is withdrawn
and the write path now refuses any binding it cannot store faithfully, reporting the bytes instead.
Next: implement Display2DThin addressing in the write path and the sampler read.

### 2026-12-07 (iu) — tiled stores and the guest's own colours in the flip buffer

`CB_COLOR0_ATTRIB` tile index 10 (Display2DThin) is now decoded into an address (thin-4KB blocks of
32x32 32-bit texels, 8x8 micro tiles at 256 B, row-major within the block) and used by the store
path, so the guest's per-pixel export lands where the guest's layout puts it. The port's approximated
composition no longer overwrites a registered buffer that the guest's own instruction list wrote,
which removes the false zero. `P2_FLIP_AT=11` now measures 256 distinct colours in 2 of 3 runs (the
guest's own words); the third run measured one colour. The runs are not yet bit-identical because how
far the paint path gets before the flip is wall-clock gated - that is the next task.

### 2026-12-07 (iv) — one decode, guest-draw measurement point

`xf_surface_offset_e` is now the single address decode for the colour stores and for `xf_texel`, so the
write and read sides agree by construction for tile 0 and tile 10 (thin-4KB blocks; 16x16 blocks for
BC3). The flip measurement is named in guest state (`P2_FLIP_AT_DRAW`) and reproduces identical bytes
across runs. At the guard draw the buffer holds one colour `ff000000`, and no registered-buffer
`[write]` is logged under the draw-gated window though the same build logs them under
`P2_GPU_PAINT_MS`; that difference is the next thing to measure.

### 2026-12-07 (iw) — gate-mode divergence disproved; T# tile field is the lead

Both paint gates provably reach the same guest draws and the same targets, so the missing
registered-buffer attribution is not a window artefact: with the window open for a whole 190 s run the
build logs no `[write]` line and the flip measures one word `ff000000`. The per-pixel path still
produces the guest's own colours into its own (offscreen) targets, with per-pixel interpolated
parameters. The sampled surfaces measure zero, and the T# tile value this build reads (15) cannot be a
valid three-bit tile mode, so the descriptor decode is the next thing to correct.

### 2026-12-07 (ix) — T# decoded from documented fields

`xf_image_decode()` replaces every T# read and takes each field from the reference's `struct Image`
layout. The sampled surface now reports `tiling_index 10` (previously misread as 15 from the pitch
field), `data_format 10`, `num_format 0`, `m_type 0`, `1920x1080`, and a base that resolves to a guest
allocation - a legal descriptor, fed to the same address decode the colour stores use. That surface
still measures 2,073,600 words of `00000000`, recorded as a measurement; which guest draw fills it is
the next question.

### 2026-12-07 (iz) — write watch and the stream's copy packets

A whole-run footprint watch (`P2_GPU_WATCH`) and `IT_COPY_DATA` dispatch were added. The stream carries
no copy packet at all, so that mechanism is not how bytes reach a surface here. The watch produced two
conflicting measurements of the same guest word - 738,469 non-zero words with `aaaaaaaa` at offset 12
in one run, entirely zero at every checkpoint up to draw 322,000 in another - and the build does not
print where that guest word resolves, which is the operand that would discriminate. That is the next
measurement, not a cause.

### 2026-12-07 (ja) — deterministic pool placement; the sampled surface holds guest bytes

The pools `sceKernelMapDirectMemory` hands to the guest are now reserved at fixed addresses, so the
32-bit words the guest forms from them denote the same bytes in every run; a registry of the mapped
regions is consulted before the old low-32 heuristic, and the watch prints the owning region, host
base, length and offset. Four runs at the same cadence are bit-identical, and the sampled surface
measures 1,280,049 non-zero words whose texels the shared decode returns (`00100100`, `aaff5555`,
`f80ff810`). The remaining question is which writer put them there; the stream has no `IT_COPY_DATA`
packet.

### 2026-12-07 (jb) — explicit attribution; the content reading withdrawn

The pool reservation and every mapped region are recorded with the guest word they yield, so
`p2_direct_describe()` names the owning pool with host base, end, length, offset and an explicit
inside/outside verdict, and lists every candidate when the 32-bit truncation is ambiguous. Three runs
are byte-identical. With that attribution in place the sampled footprint measures zero at the
checkpoint, so the earlier "1,280,049 non-zero words" reading - taken while the resolver still chose a
pointer heuristically - is withdrawn rather than restated, and the writer remains unnamed.

### 2026-12-07 (jc) — two pools, not two runs; the writer is the guest's own memcpy

Both readings of `0x08ddbf80` are named and they are two different pools. Host `0x600008ddbf80` is
pool 0's **unallocated** tail (offset `0x8ddbf80` against a guest-mapped extent of `0x8000000`) and
reads zero; host `0x6001ddbf8000` is pool 3's own allocation at offset `0x5dbf8000` and reads the
1,280,049 non-zero words (first word `100110ff`) that (ja) reported. The first pointer is what the
registry returned while a pool reservation answered for its whole 2 GiB; the second is what the
sampler's resolver returns through the 256-byte-unit base. A reservation now resolves only inside the
extent the guest actually mapped, and `p2_direct_describe_host()` attributes the resolved pointer to
`registry region 3 (mapped allocation, guest word 80000000)`. A `/proc/self/maps` scan over three word
forms confirms the fixed-placement pools are the only reproducible candidates, and it found (and
fixed) that the scan itself must never read a `---p` mapping.

A range write watch armed at guest draw #1 names the writer: 2,025 page-level stores covering every
page of the footprint (`0x20..0x7e8020`) from the HLE `libc.memcpy` called at guest `0x8be45d`.
`IT_WRITE_DATA` destinations miss the footprint (0 hits) and the stream carries 0 `IT_COPY_DATA`, 0
`IT_CP_DMA` and 0 `IT_DMA_DATA` packets, so no engine packet is involved. The footprint is empty at
checkpoint #500 and holds content from #6500, and the shared decode returns the guest's own values at
the offsets the writer covered (`100110ff` at texel (0,1), `00100100` at (1,0), `aaff5555` at (3,0),
`f80ff810` at (10,10)). Two runs at the same cadence are byte-identical over every checkpoint they
both reach (4,871 lines); the differences that had to be removed were the upload thread's run-local
coordinates, checkpoints that land inside an in-flight copy, this build's own mprotect splitting a
pool VMA, and ASLR-placed candidate mappings. The remaining question is the present copy: which draw
samples this surface and what target it writes.

### 2026-12-07 (kc) — the composition runs; its sample is real, its parameter is not

The presenting copy was never executed, and the reason was two gates in front of it, both belonging to
a debug printer: `xform_draw` returned before the paint gate unless `P2_GPU_XFORM` was set, and the
register image was only kept under the same conditions. A 40 s shade run therefore decoded 201,121
draws and executed none; a shade run without the watch word also saw `CB_COLOR0_BASE 0` and no pixel
program in every draw. Both gates now include the paint stages, and the composition no longer hands
the pixel program a null parameter table.

With the window opened at draw 1, draw #8 (PS `0x6001fcfffe00`, T# s4 = `{01f9bf80 …}`, 1920x1080
dfmt 10 tile 10, target `CB 0x01fc7680` = flip buffer 0) samples 2,062,080 non-black texels from the
render target at `0x6001f9bf8000` and composes 2,073,598 non-black pixels into `0x6001fc768000`,
registry region 3 offset `0x7c768000`. What it writes is the sampled texel times the interpolated
parameter the program multiplies by, which resolves to the uv interpolant (0.00013 at pixel (0,0),
`0000ffff` at (960,540)); the constant the vertex program writes to EXP target 12 is not reproduced,
because vertex programs are not executed. Sampling the watched word `0x08ddbf80` found no draw at all
over 200k draws: the draw set samples `0x1f9bf80`, `0x1f88900`, `0x1e61380` and `0x1e71380`. Two runs
at the same draw-bounded window are byte-identical (719 instrument lines).

### 2026-12-07 (kd) — the parameter is not the vertex program's; two distinct surfaces

The presenting copy binds T# base `0x1f9bf80`, which the sampler's resolver turns into host
`0x6001f9bf8000`; that surface is filled by the guest's own draws whose `CB_COLOR0_BASE` is the same
word, and the draw reads 2,062,080 non-black texels there. The watched word `0x08ddbf80` resolves to
`0x6001ddbf8000` (pool 3 offset `0x5dbf8000`), is uploaded by `libc.memcpy` from guest `0x8be45d`, and
no draw binds a T# with that base over 200k draws. The same word resolves a second way - as a byte
address inside registry region 1 - and the write watch armed on that reading sees no store at all,
which is why one descriptor has been able to look like two different things.

The fragment parameter is not uv: it is attribute slot 0, the position stream, as
`SPI_PS_INPUT_CNTL_0 = 0x00000000` names. The three-pixel line shows the composed value as the sampled
texel times the interpolated pixel position (parameter `(960.5 540.5 0 1)` at the middle pixel, word
`0000ffff`). The guest's value for that parameter is its vertex program's export; the vertex walk lost
two decode defects this pass (SALU encodings matched as `V_MUL_F32`; a 64-entry VGPR file) but the
MUBUF destination still lands where the arithmetic does not read, so EXP 12 evaluates to `(0 0 0 0)`.
Determinism is now exact: `P2_GPU_TRACE_MAX_DRAW` bounds painting and printing by guest draw index, and
two runs produce 121 identical instrument lines.

### 2026-12-07 (ke) — the parameter is not an attribute; the operand class is the defect

Mapping PARAM0 to attribute 2 - the colour block the vertex program's EXP 32 exports, per this file's
own fetch note - was measured rather than argued: it interpolates to `(0 0 0 1)` in this frame's vertex
records, the fill draws compose through the same parameter, and the surface the presenting copy samples
turns black (2,062,080 non-black texels becomes 0). So the parameter is not a fetched attribute at all.

The vertex trace's `v4=v128(3.85e-34)` is explained by the bytes: `0x07bffea0` - the low word of the
body pointer in `s0` - as a float is `3.86e-34`, and operand code 128 is being read as SGPR 0 because
`xf_src_kind()` classifies `0..255` as SGPR and `256..511` as VGPR while the GCN VOP encoding is the
reverse. The same helper serves the fragment operand reader, which is why the multiply line has read
`s4294967295` since (ja). That classification is the next measured change; the two draw-bounded runs
remain byte-identical (121 lines, md5 `1c53464c81980079b3bf5cb6675e2fea`) and the flip words still differ
from the decoded texels by the interpolated position factor.

### 2026-12-07 (kf) — the operand polarity was a misdiagnosis, corrected against the reference

The (ke) claim that `0..255`/`256..511` were inverted was applied and measured: under it the
presenting program's four multiplies take `s4 = 9.174e-38` (`0x01f9bf80`) and `s5 = 1.469e-38`
(`0x00a00000`) - the T# words - as factors, the export stops being sample-derived, and the composition
refuses to write. The vendored `OperandFieldRange` in shadPS4's `instruction.h` (scalar `0..103`,
constants `128..208`, float constants `240`, vector `256..511`) says the original polarity was right,
so that claim is superseded.

What was actually wrong is the `code & 127` fold: every code below 256 was read as an SGPR, so the
constant codes silently read registers and `104..127` read `s0` - hence the vertex walk's
`v4=v128(3.85e-34)`, which is `0x07bffea0`, the body pointer in `s0`, as a float. The reader now
implements the reference's exact field set with an explicit invalid class, and both the vertex and
fragment walks share it. Measured: `v5=v242` reads `1.0`, `v4=v128` reads `0.0`, and the composition
still samples 2,062,080 non-black texels.

The three named pixels still disagree because the vertex chain's matrix operands `v4..v7` are zero
when the chain runs - no instruction in the walked range loads them - so EXP 12 is still `(0 0 0 0)`.
The presenting program's own words and per-ALU operands are now printed, so that comparison is
byte-level. Determinism: 165 identical instrument lines, md5 `2944ffb1beb2f21092fac483ae07d8ad`.


### 2026-12-07 (kh) — the front-end is message-driven; the title controller is never ticked

`P2_APP_DIFF`, `P2_TASK_DUMP` and a repeatable `P2_CODE_COUNT` (with `P2_CODE_COUNT_PEEK` /
`_PEEK_ADDR`) turn the frame loop and the front-end into time series. Measured: the driver object's two
listener vectors hold 2 and 4 callbacks and only run with a system event in hand (never, in any run); the
app's fields advance at 60 Hz, so the 60 Hz beat is the driver's event pump plus present, not the app
update. The front-end state machine `0x403000a0` (jump table on `this+0x220`) is invoked as a message
handler from the multiplexer fallback at `0x40807052`; over 22 s it is seen in exactly two states — 1,599
hits in state 0 (loading) and 1,725 in state 1 — and never leaves state 1, which tests
`[launcher+0x88]->0x1c == 1`: the `TitleStateController` that `0x402fa700` allocates and `0x40350980`
constructs. Its update `0x40353910` and the streaming predicate `0x402d6680` are executed zero times, and
the multiplexer's per-handler call site `0x40807030` never runs, so neither a tick nor a message ever
reaches it.

**Next step.** Find and measure the call site that must tick or register the TitleStateController: its update 0x40353910 and the handler call 0x40807030 never run.

### 2026-12-07 (ki) — the fetch probe was measuring the wrong addresses; the title controller is attached and updated, and still never advanced

`P2_CODE_COUNT` takes an *offset* (`img->base` 0x40000000 is added by `host_of()`), so the previous pass's
absolute addresses protected `0x8033e000`, `mprotect` failed, and the gate switched itself off while
printing nothing — the "zero hits" that (kh) reported for `0x40353910` were an instrument defect, and
`0x40353910` is in any case inside a jump table, not a function. The arming path now reports
`NOT armed: <errno>`. With offsets, and with three new gates (`_PEEK_OFF`, `_PEEK_PTR`, `P2_PEEK_SCAN`),
the front-end turns out to be a screen driver: `0x408072d0` compares the screen id its dispatcher returns
against `[router+0x78]` and runs the leaving entry's `+0x58` / entering entry's `+0x28` from a table of
0x90-byte entries at `[router+0x10]`. Screen 1 is entered (`0x403002a0` runs) and calls
`[launcher+0x88]->vtable[0x18]` = base attach `0x4033e6c0`, whose class hook `0x40350c50` resets
`[0x1c] = 0`; slot 0x28 of the same base vtable delivers per-frame messages (types 1/2/3/0x23) to
`0x40351370`, and the type-1 update `0x403514a0` runs. What never runs is the controller's state machine
`0x40353900`/`0x40353960` (zero in 30 s) and the delegate its attach queues (`0x40351070`, via
`0x4081cb00`, a vector push_back): nothing drains that queue, so `[0x1c]` stays 0 for ever.

**(kj)** The queue `attach` fills is a real `std::vector` (two pushes, reallocation 0x30 -> 0x60 bytes), and the only code that drains it is the async pump `0x4039ec60` at the tail of `DoUpdateFrames`, which is dormant because `driver+0x1e4` stays 0 and the site that sets its bit 0x40 (`0x403a03c3`) never runs. Slot 0x148 belongs to shared service interfaces (`IPopNet`), not to the title controller. `libSceSaveDataDialog` (stubs 211-213) is unimplemented and sits on that frame tail.

**(kk)** The queue question is settled from two directions: the reference `SexyAppBase::ProcessDeferredMessages` walks a `std::deque<MSG>`, not a vector of delegates, and the stub NIDs resolve the frame tail `0x4039ec60` to a common-dialog result pump whose save-data arm owns that queue. `docs/BLOCKER-REFERENCES.md` now records, per pass, which of the 14 checkouts covers each blocker, so no pass re-derives coverage.

**(kl)** Six more checkouts (20 total) were swept in the pass that added them. B4 now has a complete reference to adapt (`ChonkyStation4` `SceSaveDataDialog.cpp`: statuses 0/1/2/3, `UpdateStatus` stepping 2 -> 3, `GetResult` refusing unless 3, all seven NIDs) and B6 gains a real GCN -> SPIR-V translator (`orbital-qemu` `hw/ps4/liverpool/gca/gcn_translator.cpp` with `gcn_disasm`/`gcn_analyzer`). `oosdk_libraries` is recorded as not-HLE, and `sceSystemServiceReceiveEvent` is uncovered by all 20.

**(km)** The per-screen table is built by guest code, not missing: `0x40806af0` installs 8 slots from the app at `0x402faaa3`, and `P2_CODE_COUNT_PEEK_REG` proves every slot is copied from a screen definition whose handler vector is `{0,0,0}`. The app then writes each screen entry's enter/leave/delegate and never touches the handler lists, so what is missing is a registration (an AddHandler for the 0x48-byte entries), not a construction. No reference in the 20 checkouts implements the PS4 screen router, so this stays guest-side.

**Next step.** Find why the front end never requests a screen: the switch driver 0x40806df0 has 0 hits, so id stays 0 and no controller can register.

## Performance gate (applies from M3 on)

Every phase from M3 has to clear all three, measured, not estimated:

1. **60 fps stable** at 1080p on the floor hardware (6 GB VRAM, 5 GB system RAM, Vulkan 1.2), with
   the flip rate printed by the run as the evidence.
2. **No shader or pipeline creation during a presented frame**: everything the title/front-end path
   can reach is compiled and its pipeline cache warmed before the loading screen ends, and the
   precompile count is printed.
3. **Counters not regressed**: packets/buffer and draws/buffer within noise of the recorded baseline,
   or the movement explained in the same BOOTLOG entry.


**(ko)** The title controller is ticked: its own machine `0x40351c00..0x40351fc0` is entered only on type-1 messages (well below frame rate: the handler counts 1,223 entries per run against 657 presented frames) from the type-1 handler, passes its `PeggleScenery` readiness check and reaches state 2, where it returns at `0x403353a0` because `MultiplayerModeStateModel`'s state dword (`[ctl+0x68]`, RTTI `0x40c303a8`) is 0; the writers that set it to 1/2 are `0x4033593a`/`0x40335a26`. The phase the app polls (`+0x1c`) is written by `0x40352514` (phase 1 and `+0x20` = 6 in one qword) inside the title-scene completion path `0x40352410`, so it is a consequence of the mode gate, not a missing call. `0x40353900` is a different class's slot and its constructor `0x40353330` never runs, superseding (ki). M5's dialog half moved from `planned` to implemented for the imported set: `libSceCommonDialog.sceCommonDialogInitialize` and six `libSceSaveDataDialog` exports, with the 0..3 status model and the `0x80B800xx` errors from resogun-recomp `src/runtime_services.c:265-315` and the result layout from shadPS4 `savedatadialog_ui.h:186`. The frame-tail arm that polls them is still dormant ((kj)), so the stop does not move yet.

**Next step.** Find the caller that sets MultiplayerModeStateModel's state dword to 1 or 2 (writers 0x4033593a/0x40335a26): the title controller's state 2 returns at 0x403353a0 until it is nonzero.

**(kp)** The title gate's writers are now named from the guest's own code, and the missing piece is a
message, not a call. `[ctl+0x68]` is the service-locator result for `type_info 0xc303a8` (set in the
attach `0x350c00`, re-derived in `0x352660`, so the object exists and is resolvable). The state-2
handler `0x351d60` calls the scene builder `0x3520e0`, which returns while that model's dword is 0 and
otherwise builds and sets `[ctl+0x20] = 1`; a second exit at `0x351dc3` tests the one-byte flag at
`[ctl+0x38]` and is never taken either. The dword has three writers: `0x335880` (store 1, no direct call
site anywhere in the image), `0x335970` (store 2, reached only from the model's message handler
`0x3353d0`, message type `0x1c` with `[msg+0x10] == 0`) and the reset to 0 (`0x3368f0`). All six probes
on that path (`3353d0`, `3368f0`, `352300`, `3521f0`, `335b10`, `336970`) measure **zero hits**, so the
model is registered, resolvable and never updated: a delivery problem, not a construction or an HLE gap.
B1 stays guest-side (no checkout implements the router or the model). The pass's implemented work is
`scePthreadMutexTimedlock` (`libkernel` `0x21A7C8D8FC5C3E74`), which used to answer 0 without taking the
lock; `docs/MODULES.md` and `tests/test_pthread.c` carry it. Export count 284 -> 285.

**Next step.** Name the pump that should deliver a type-0x1c message to the registered
MultiplayerModeStateModel: its update `0x3353d0` has 0 hits, so the mode dword stays 0 and the title
scene is never built.

**(kq)** The title gate's blocker is now a named missing pump, not a message. The probe's silence was
retracted first: `P2_CODE_COUNT` arms before the guest starts and prints only on execution, so an 8–9 s run
that ends before the front end reaches its title state machine reports the same nothing as a function that
is never called — `0x351d60` measures 0 hits at 14 s and 1 hit at 20 s in one build. With the probe armed
long enough (and now printing `[gate] code count summary:` at run end), `0x336970` (model ctor) and
`0x3520e0` (scene builder) each measure 1 hit, `0x335a60` 0 (consistent with the gate), and both
`0x3353d0` (`HandleMessage`) and `0x3345c0` (`MultiplayerModeStateController::Start`) 0. A breakpoint on the
front end's shared `Service::Start` `0x33e6c0` names every service a 20 s run starts: `MainController`,
`UnlockMessageHandler`, `DLCMessageHandler`, `MainModalDialogController`, `InitStateController`,
`TitleStateController` — six, and the mode controller is not one of them. The attach `0x2fa700` builds nine
services at `ctl+0x80..+0xc8`, `Init`s each, and starts only the two embedded handlers at
`ctl+0x148`/`0x188`; the delegate add `0x33e930` sees exactly those two, so nothing ever puts the mode
controller on an active list. B1 is therefore the front-end start/add pass for that nine-service array: the
`Start` body `0x3345c0` is the only code that resolves `type_info 0xc236f8`, calls `0x1fb500(·, 2)` and
builds the session and player-list objects, and it has zero executions. Guest-side, and uncovered by all 20
checkouts (see `docs/BLOCKER-REFERENCES.md` (kq)).

**Next step.** Name the condition under which the title front end starts `ctl+0x80..+0xc8`: the only start
triggers observed are the two embedded handlers and the delegate add `0x33e930`, and the mode controller
never appears on either.

**(kr)** The owner of the title gate was named at runtime: breaking at `0x2fa700` shows
`Sexy::MainController` (`0x5555…0d20`, vtable `0x40c2fd70`, RTTI `14MainController`) and the call stack
`MainController::Start` (`0x33e6c0` → `[vtable+0x58]`) from `0x178231`. That object owns the model
(`[X+0x68]`), the `TitleStateController` (`[X+0x88]`), the mode controller (`[X+0xb8]`) and six other
services; its `Init` (`0x2fa290`, via `[vtable+0x48]`) and `Start` (`0x2fa700`) each run once, and every
method that follows Start in its vtable (`0x2fb020`, `0x2fb300`, `0x2fa250`, `0x2fa060`) measures 0 hits in
a 16 s run. The type-`0x1c` producer is likewise measured dead: the only two sites that write that type,
`0x304fe3` and `0x3050d4` (in `0x304fa0`/`0x305090`), have 0 hits in 20 s, and the class they belong to is
the session `MultiplayerModeStateController::Start` constructs — a cycle in the guest's own design. B1 is
therefore MainController's activation step, guest-side and uncovered by all 20 checkouts.

Also landed: `P2_FRAME_DUMP_ALL=1` now really dumps the guest's flip buffer (the old guard compared against
the composition sequence, which is empty on this port, so no frame was ever written). The first two dumped
frames are 1920x1080 with **0 non-black pixels** — the presented surfaces contain no pixel data at all,
which is the honest visual state of the port and the baseline any later rendering pass must move.

**Next step.** Find what activates `Sexy::MainController` (slots `0x2fb020`/`0x2fb300` never dispatched):
that step starts the nine services and with them the mode controller whose `Start` builds the session that
sends type `0x1c`.

## 2026-12-08 (ks): the wrong premise is retracted; the start mechanism is measured
`0x2fb020`/`0x2fb300` are `MainController::Shutdown` (multiplexer flush, `IPopNet` leave, then destroy
`[+0xc0]`…`[+0xa0]`), so their 0 hits do not describe a missing activation step — (kr)'s blocker sentence is
withdrawn. What starts a service is the multiplexer add `0x33e930`, which starts its argument (measured on
`MainModalDialogController`); the guest performs exactly two such adds, both for handlers embedded in
`MainController`. `0x3345c0` has no direct caller in the image and is only a vtable slot, so it can run only
through an add of `[X+0xb8]` that the guest never performs. The message pump is alive: `0x3514a0` backtraces
through `[X+0x1a8]` and `[X+0x20]` to `0x40806ada`. B1 therefore becomes "the front end never registers a
mode", still guest-side, still uncovered by all 20 checkouts (two more sweeps this pass:
`MultiplexMessageHandler`, `IMessageHandler`).

The frame question is answered with measurements instead of a fix: the registered flip buffer holds 0
non-black pixels at flip 1 and at flip 600, and no draw in 18 s targets it (no `[target]` line), so the
composition pass never runs and the copy-back is not the defect. Counts on the unchanged binary: 40 s —
3,758 buffers, 1,578,117 packets, 194,064 draws, 1,879 flips at 59.9/s, 419.9 packets and 51.6 draws per
buffer (baseline 412–424 / 50.3–52.4); 20 s — 319.3 / 33.4. `cmake --build build` clean, `ctest` 6/6.

**Next step.** Find the front end's mode-selection step (what would add `[X+0xb8]` to the multiplexer at
`[X+0x20]`), starting from the screen registry `0x40806af0` whose 8 slots are never selected.

## 2026-12-08 (kt): the screen/mode owner is named, and the selector is measured at 0
`0x40806aa0` is the per-frame screen pump: `[rbx+0x10]`/`[rbx+0x18]` bound an 8-slot table of 0x90-byte
entries, `ecx = [rbx+0x78]` is the current index, and `call [rax+rcx+0x88]` dispatches the active screen
before tail-jumping into the draw step `0x408072d0`. At runtime the stack is `MainController+0x1a8` (the same
object the (ks) backtrace showed), the table is 8 slots (`0x480` bytes), and `[stack+0x78]` is **0 in every
sample**. `0x40806af0` only empties the table. So the blocker is a measured condition: the front end never
pushes a second screen and never adds the mode controller `[X+0xb8]` to the multiplexer, and `0x3345c0` has no
other entry path. Input is excluded as the gate (the pump runs every frame while `scePadOpen` is unreached);
`ScreenStack` is NOT COVERED by all 20 references.

The black frame stays as measured in (ks): 0 non-black pixels of 2,073,600 at flip 1 and flip 600, and no
draw's target maps to a registered flip buffer, so the composition pass never runs — unchanged this pass, since
the front end still has no scene to compose. Counts: see the (kt) BOOTLOG entry; build clean, `ctest` 6/6.

**Next step.** Find the caller that pushes a screen onto the table at `[stack+0x10]` /
`[stack+0x18]` (or adds `[X+0xb8]` to `[X+0x20]`) — the remaining upstream of the front end's own navigation.

## 2026-12-08 (ku): input is measured out as the gate; the sequenced start exists but is dead code
Two new facts. (1) The pad path is not blocked inside the API: `P2_TRACE_IMPORT=scePad` shows
`scePadInit -> 0 from guest 0x405f12da` and no `scePadOpen` at all, and `0x405f12b0` builds four pad objects with
unopened handles (`[+0x1e0] = -1`) after testing only `scePadInit`'s return. (2) `MainController::Start` `Init`s
all nine services, the mode controller included (`0x2fa8ab`), so only `Start` is missing — and the image's one
sequenced start (`0x40337f10`, `IsStarted` then `Start` on `[rbx+0x80]`, advancing `rbx` by 0x88 per step) has
**0 hits and no reference anywhere** (no call, no pointer, no rip-relative address, checked after relocations).
That routine is dead code in this build, which is the blocker in its third and sharpest form.

Counts (binary with the new `P2_TRACE_IMPORT` path, trace off): 40 s — 3,796 buffers, 1,603,378 packets,
197,712 draws, 59.9 flips/s, 422.4 packets and 52.1 draws per buffer (baseline 412-424 / 50.3-52.4); 20 s —
322.8 / 34.0. `cmake --build build` clean, `ctest` 6/6. Frame state unchanged: 0 non-black pixels, no draw
targets a registered flip buffer.

**Next step.** Find the caller of `0x40337f10`'s state machine — the object whose state table would hold it — or
the equivalent start loop in the reachable front end; the startup sequence that starts MainController's services
is linked but unwired.

## 2026-12-08 (kv): write-watch settles the table — one push, selector never written
Hardware watchpoints on the table object's `begin`/`end`/selector across a 22 s run give three stores total:
`0x408079e8` (`begin`), `0x408079e4` (`end`) and `0x408075d7` (`end += 0x90`, one `std::vector::push_back`).
The selector `[+0x78]` is never written. So the table is a one-element `std::vector<Screen>` and mode selection
never happens by any mechanism; (kt)'s per-slot field readings are withdrawn as stale-register artifacts.

Code and tests unchanged this pass (the (ku) binary): `cmake --build build` clean, `ctest` 6/6, and the 40 s
baseline figures from (ku) stand (422.4 packets / 52.1 draws per buffer) because no source changed.

**Next step.** Find where a second Screen would be pushed from: the caller of the `push_back` helper around
`0x40807541` (whoever builds the Screen list) and the code that owns the selector field, since the guest only
ever constructs the title screen.

## 2026-12-08 (jw) — the data imports are libstdc++ singletons, and they are bound
The loader's own report named the 17 libc data imports the port could not bind: the three
`__cxxabiv1::__*_class_type_info` vtables, four standard `type_info` objects, four standard exception
vtables and the iostream globals. Every one is a *singleton* whose Itanium layout is frozen, so they
are served from the host's libstdc++ objects, and libc `__dynamic_cast` (unregistered until now, so
every guest cast answered 0) forwards to the host CXXABI entry point. Measured: 1,041 of 1,050 data
slots bound (was 1), 286 exports, two 20 s runs exit 0 at 59.7 flips/s with 47,132 / 46,522 draws,
`ctest` 7/7 including the new `rtti` test. Nine slots keep a thunk (`_ZSt4cout`, `_ZSt4cerr`,
`_Stderr`, `_ZSt4_Fpz`, `_ZSt7_BADOFF`, `Need_sceLibc`) because their guest-side shape is unmeasured.

**Corrections to (kt)/(kv), from measurement.** The screen table is built with **8** entries
(`0x402faa9e` passes `esi = 8` to `0x40806af0`; runtime probe at `0x806af0` reads `rsi = 0x8`), the
vector spans `0x480` bytes, and the selector `[router+0x78]` reads **0** at the pump — not "one push
and the selector never written". The screen switch `0x40806df0` is never called (0 hits in 14 s), and
`MultiplayerModeStateModel`'s handler `0x3353d0` is entered **0 times in 20 s** while the model
object at `[ctl+0x68]` exists with state 0. The gate is therefore unchanged and now precisely
located: the model is constructed, resolvable and never messaged.

**Withdrawn.** The (jc) BOOTLOG entry's claim that `gpu/`'s `IT_COPY_DATA` handler enabled the
composition pass: `p2gpu` is not linked into `p2boot` (`nm` finds 0 `CommandProcessor` symbols) and
the submitted stream carries no 0x40 packet.

**Next step.** Name what should deliver a message to `MultiplayerModeStateModel` (its handler
`0x3353d0` never runs) — the owner of the register list the model would be added to, since the model
itself is alive.

## 2026-12-08 (jx) — the title gate is a load flag written by a spawned thread
The flag the gate reads is `app+0x6ee` (condition (A) of `0x402ece70`), and it has exactly two writers:
the reset `0x4039c1aa` (=0) and `0x4039f82a` (=1). The `=1` writer is the body of a thread, not a message
handler and not the finish-load tail: `0x4039f840` guards on `app+0x6ed`, sets `app+0x748`/`app+0x6ed`,
then `jmp 0x404b9a90` with `rdi = 0x4039f810`, `edx = 2`; `0x404b9a90` names the thread from
`0x409736e0` (`"SexyThread"`) and calls the `scePthreadCreate` wrapper `0x404b9970`; `0x4039f810` makes one
virtual call (slot `+0x98`) and writes `app+0x6ee = 1`. `0x4039f840` is referenced by nothing statically
(no `e8/e9`, no `lea`, no absolute pointer in the raw image), so it is a vtable method.

Measured this pass: the load reset runs (`0x4039c1a3`, 1 hit; it writes `0x6ec=1`, `0x69e=1`), the four
`app+0x6ef=1` stage handlers and the loader update `0x4039d8b0` read 0 hits at 12 s, and no `SexyThread`
appears in the thread log. **The zero counts are not promoted to conclusions:** `0x178db0` measured 1 hit
then 0 hits across identical runs, and `0x39d8b0` reads 0 although (el) puts it on the per-frame path, so
the code-count probe has to be validated (against the present path `0x3a1dc0`) before its zeros are used.

**Superseded.** (jw)'s "both never run because `0x40178dc0` is never entered" — the two `0x6ee` writers are
in different paths. The finish-load thread is real and is logged (`FinishLoadThreadProc ALIVE … fn
0x40178db0`), but it never returns (wrapper return site `0x4b9a6f`, 0 hits) and never reaches its first
import (`sceKernelGetProcessTime` from `0x40178de8` is absent from the import trace).

**Next step.** Validate the probe, then re-run the load-completion chain at 40-70 s, where (el) already
observed `loaded=1`/`loadedB=1` at ~14 s, and name the scheduler that should tick the loader object whose
update `0x4039d8b0` is the only reader of `0x6ec` in the image.

### 2026-12-08 (jy) — the load completes; the app update loop does not iterate
Two 40 s `P2_APP_STATE=1` runs, 31 samples each: `loaded(0x6ee)` 0 -> 1, `loadedB(0x6ef)` 0 -> 1, `b8d`
1 -> 0, `b8e` 1 throughout. The loading state machine therefore completes on its own, and the (jx) headline
("the title gate is a load flag") is withdrawn: `0x402ece70` is `A && B && ((C|D) & E)`, `D` is fixed at 0
because `app+0xb8e` is 1 for the whole run, and `A` is satisfied after the load, so the live predicate is
`B && C && E` — `module->[0x3c]`, the virtual call `module->[0x30]->[8]->vtable[0x40]()`, and
`0x402ac130(module->[0x28]->Get(0x40c19318))`.

The blocking measurement: **`frames(0x638)=1` in all 31 samples of a 40 s run** while the same run keeps
presenting frames. Per (el) that byte counts `DoUpdateFrames` entries, so the app's update loop runs at most
once and the screen machine cannot advance — the frontier is the loop, not the screen table, the mode model
or the loader.

**Next step.** Read the exit condition of the loop that calls `Run` (`0x39d8b0`, the only reader of the
loading flag) from `main 0x364510` -> `0x19b100`, and check whether it leaves after one iteration because of
a served import (the main thread is not inside an import at timeout, so the loop is either gone or spinning).

### 2026-12-08 (ka) — the frame loop is not the blocker; the gate's service lookup is
`incl 0x638` is executed hundreds of times per run (`0x4039ea86` / `0x4039ea8e`, the two sites inside
`DoUpdateFrames`), so the (jy)/(jz) claim that the update runs once and stalls is withdrawn — and so is
`frames(0x638)` as a liveness counter: a pointer peek at the increment site returns the same
pre-increment snapshot on consecutive hits (`[+0x638]=0`, `[+0x63c]=10`, `[+0x658]` advancing), so the
counter and the hit totals are instrument artifacts. The App singleton is constructed once and the
present path is healthy (59.7 flips/s, 0 unresolvable packets).

What stays measurable is the gate. `0x402ece70` polls `0x40178c60(0x402df5d0(module->[0x10], 0x40c1f090))`,
i.e. `+0x6ee` of whatever the service lookup returns; that byte is 0 for every poll except one in 40 s,
while the singleton's `+0x6ee` is 1 after ~14 s. `__dynamic_cast` is called 0 times, so RTTI is not
involved. The screen stays 0, `0x3353d0`/`0x3353c0` get 0 hits, `scePadOpen` is never called.

**Next step.** Print the gate's three pointers (`module`, `module->[0x10]`, the lookup result) with their
`+0x6ee`, once a second, to show whether the lookup returns another subobject of the same App or a second
App-like object.

## 2026-12-08 (kb): the gate's object is a screen, and it does activate

Superseding the "condition B is 0" note: `[MainController+0x80]` is a 0x40-byte front-end screen built at
`0x402fa71f` with constructor `0x402ecd60`; its `+0x3c` byte read `0xDD` (our own freed-block poison,
recycled into a fresh allocation) and is now 0 after the allocator fix. The byte is set to 1 by the
object's own handler `0x402ecfe0` when the pump `0x40806aa0` passes it the type-`1` message, and that does
happen (measured `+0x38` 0→1, `+0x3c` 0→1, `+0x28`/`+0x30` populated). The gate at `0x402ece70` still
returns 0, so the remaining terms are C (`screen->[8]` null) and E (`0x402ac130` on the `0x40c19318`
lookup). `0x3353d0`/`0x3353c0` remain 0 hits, `scePadOpen` is never called, the router is never located,
and the presented buffers are 1 colour / 0 non-black pixels over 2,073,600 pixels.

## 2026-12-09 (kc): the gate passes — the stall is controller state 2

Superseding `kb`'s "the gate never becomes true": with an always-on probe (no code-count trap) two
independent 40 s runs show the app's screen state `[switch+0x220]` moving **0 → 1 at the 8th sample and
staying 1** (monotone, 32 samples each). Case 0 returns state 1 only when `0x402ece70` is true, so the gate
does pass. The blocker is one step further on: the TitleStateController's inner state `+0x20` reaches 2 and
its ready byte `[ctl+0x60]+0x88` becomes 1, but state 2's body (`0x40351d60`, which already calls the title
builder `0x403520e0`, 56 hits in 20 s) exits unless `[[ctl+0x38]]` is nonzero, and that byte measured 0 in
all 32 samples of both runs. So the controller never reaches state 3, `phase(+0x1c)` stays 0, and app case 1
(`0x403000e6`, requires `phase == 1`) never advances. Composition remains blank: 1 colour on all 2,073,600
pixels, 0 non-black.

## 2026-12-09 (kd): the stall is an unsignalled completion flag, not a detached screen

The title controller's state 2 waits on a 1-byte flag that its own init allocates (`0x40914b30(1)` at
`0x40350cf0`) and stores at `[ctl+0x38]` (`0x40350d10`, measured with an object write watch). The same init
appends a completion callback (`0x403630d0` setter, flag captured) to a `std::function` vector at `+0x108` of
a 0x130-byte object at `[ctl+0x40]` and starts that object (`0x402e3490`). The flag is never set: a 40 s watch
on the byte logged zero writes, and the 0x130-byte object's fields never change across a 45 s run. Controller
state goes 0 → 2 and stops; `phase(+0x1c)` stays 0 in every sample; app screen state is 1. Presented
composition remains 1 colour, 0 non-black. The next target is the manager that is supposed to invoke that
object — it is reached through the vtable (no direct callers of `0x402e3490`), which is also the likely owner
of the front end's still-detached screen (`module+0x30` = 0).

## 2026-12-09 (ke): the blank frame is the guest's own clears; the paint window was closing too early

Two measured results. First, a bug in the software paint window is fixed: `paint_left` began at `-1` and the
countdown ran on every to-screen draw, so the first present copy closed the window before any content draw was
painted (`paint_done=1` at draw #8; only present copies #8/#47/#86/#87/#88/#127/#165 were ever shaded). With
`paint_left > 0 && --paint_left <= 0`, content draws #9..#425 execute and their exports are measurable.
Second, with that fixed the composition is proven complete and its input is empty: draw #8 covers
2,073,600 pixels and writes 2,073,600 pixels to the registered buffer, sampling a surface that holds
0 non-black, because the content draws it composes are clear passes (`-> ff000000`, 0 non-zero channels). So
the flip buffers are black because the guest draws only clears — the title scene is never built, which is
downstream of the controller stall (state 0 → 2, `phase(+0x1c)` = 0). The next target is the sender of message
type `0x16` for the handle at `ctl+0x50`.

## 2026-12-09 (kf): the callback is wired correctly and nobody invokes it

The completion flag's callback is registered exactly as intended (setter `0x403630d0`, capture == the flag
address, vector `task+0x110`, n=2) — `ke`'s "empty vector" was a wrong-offset read. What is missing is delivery:
the controller's message entry `0x40351370` has no call site at all, its three message children
(`+0x70/+0x78/+0x80`) were never attached (all 0), and its only holder — the app switch at `+0x88` — uses it
solely to test `[ctl+0x1c] == 1` at `0x403000ed`. So no message reaches the messenger (`+0x48`) or the hub
(`+0x58`), the task's callback vector is never invoked, the flag stays 0, phase stays 0, and app case 1 never
takes over. The front-end screen is still detached (`module+0x30` = 0) although `[R+0xd0]` holds the screen the
module handler would attach; the driver's hide path is unconditional while its show path is conditional on
`entry_new[0x18] || entry_new[0x8]`. The next target is the widget/screen-tree dispatcher that should call the
controller's `onMessage` slot.

## 2026-12-09 (kg): the type-0x16 producers are the app's own interface methods; the invoker is messenger slot 7

`kf`'s "no type-0x16 producer exists" is superseded: 23 sites build type-0x16 messages, and the ten producers
(`0x40301ed0` + nine siblings) are gated on `[*(0x40ca8330)+0x69e]` (measured 1) and dispatch two-float messages
to `[this+0x180]->vtable[5]`. They are held in the runtime-filled interface tables at `0x40c2fe80`–`0x40c30200`,
so nothing in guest code calls them directly. The flag's real trigger is a **type-0xe** message at the controller:
messenger slot 5 (`0x402e4770`) → slot 7 (`0x402e4960`) → `task->vtable[5]()` and `task->vtable[6]()`, which run
the `task+0x110` vector; the handle's 0x16 handler ends in a bare `ret` and cannot set the flag. The reset
hypothesis is disproved (one controller, one init, stable addresses across 40 s). Driver locator corrected
(base `+0x10`, capacity `+0x18`), still unanchored because `screens[]` is empty. Next: name the class that
registers the `0x40c2fe80` interface family and measure who is supposed to invoke it, and the same walk for the
type-0xe sender.

## 2026-12-09 (kh): the controller's screen build is gated by a state byte that never leaves 0

`0x403520e0` (called from the state-2 body at `0x40351d81`) is the step that would create the controller's child
screen (0x198 bytes, vtable `0x40c2fc90`) into `ctl+0x70`, call `0x403630f0` on the flag object and set
`[ctl+0x20]=1`. It returns immediately because its first act is `0x403353a0([ctl+0x68])`, i.e.
`*(int*)[ctl+0x68] != 0`, and that state is **0 in every sample of every run** (measured with the pointer, the
state and the `+0x10` payload printed together). `kg`'s interface/message theory is superseded as the *first*
cause: the type-0x16 producers are downstream of a child object that is never built. Next: name the class owning
the `[ctl+0x68]` struct (setters at `0x4033593a`/`0x40335a26`, `0x40336856`/`0x403367ce`; reset called from the
app switch at `0x402ff8e8`–`0x40300009`) and find what drives it into state 1 or 2.

## 2026-12-09 (ki): the gate is message-driven (types 0x1c/0x1f) and the sender's queue is never filled

`0x40351370`'s type switch shows exactly what moves `[ctl+0x68]`: a **type-0x1c** message → state 1 and a
**type-0x1f** message → state 2, each via `lookup(map, 0x40c303a8)` and `0x40336760`/`0x403367e0`. A second path
exists: the manager functions `0x40337d11`/`0x40337d73`/`0x40337f37`/`0x40337fb4` set the same state directly
from `0x40337c50`, a **queue dispatcher** whose first act is `if ([this+0xa8]==0) return;` and which has **no
direct callers**. So the sequencer waits on a queue push, and that push is the next target. 106 `lea` xrefs into
`0x40c2f000`–`0x40c30400` are recorded in BLOCKER-REFERENCES.

2026-12-09 (kt): the front end's gate is re-measured from the guest, not the probe's arithmetic. Gate term C is
the screen manager's visibility predicate for the current screen record: the type-1 message handler installs it
(`0x402ed02b`), it evaluates true, and that is what moves the router out of mode 0 (`0x403000ce` -> `0x403000da`).
The 0 seen afterwards is the engine's own release, and the gate is never consulted again. What actually holds
the front end is the controller's load-completion signal: `[ctl+0x38]` gets **zero writes** in a 25 s run
(`P2_WATCH_CTL`), and `[ctl+0x1c]`'s only writer stays the ctor, because the phase raiser `0x40353960` has no
reference anywhere in the *relocated* image (`P2_SCAN_FN`: 0 live slots). The title request itself is delivered
end to end: `app[0x69e]=1` -> `0x40350fce` -> `[ctl+0x40]->vtable[0x18](1)` (`0x402e3490`) -> its `std::function`
listener (`0x40803980` -> `0x402e3f30`) -> `0x402c0d60`. M3's exit criterion is unchanged and still unmet; the
named dependency is the invoker of `[ctl+0x40]+0x108`, the callback that sets `[ctl+0x38]`.

2026-12-09 (ku): the completion path is wired correctly and never started. The controller ctor pushes the
flag setter (`0x403630d0` on `[ctl+0x38]`) into the transition object's `+0x110` list (measured `n=2`, invokers
`0x407f2f00` and `0x40803960`), and the only method that fires that list (`0x402e3180`) is gated by `+0x129`,
which only `0x402e3050` sets, which needs `+0x128` from `Start` (`0x402e2f20`) — and all three are **never
executed** in a 20 s run while `SetMode(1)` is. Every host-side candidate is excluded by measurement: 0
unimplemented imports, all 19 `sceFios*` calls succeed with `want == got`, the loading thread finished, and the
guest never calls `sceSaveData*`. M3's exit criterion is unchanged; the front end needs the engine's screen
registration, which would post the controller's `0x1c`/`0x1f` messages and start the transition.

2026-12-08 (kv): the phase raise is a vtable slot that is installed and never dispatched — which **corrects**
(ku)/(kt), where the raiser was called dead code. The image's RELA table has exactly one record pointing at
`0x353900` (`r_offset 0xc374c8`), and that is the slot the runtime reports at `0x40c374c8`: `0x40353900`
tail-jumps into the body `0x40353960`, which reaches `mov DWORD PTR [rbx+0x1c],1` after it builds the scene
(`0x40352ae0([ctl+0x48]+0x110)`, scene `[vt+0x10]`, `0x402e5ec0(ctl+0x88)`). Measured with
`P2_CODE_COUNT=353a18`: **0 hits in 25 s** while the run holds the title gate at mode 1 / phase 0 / state 2. The
controller's virtual table is now fully enumerated from RELA (`0xc37300..0xc374f8`, 20 class methods plus the
shared `0x33e5d0..0x33e720` cluster), so the missing step is narrowed from "the engine's screen registration" to
a named slot: nothing dispatches `+0x1c8` on the controller. The alternative writer `0x40352514`
(`+0x1c = 1, +0x20 = 6` in one store) stays unmeasured because the code-count trap dies with exit 139 on page
`0x40352000`; fixing that diagnostic is the precondition for the next measurement, not a game change. M3's exit
criterion is unchanged and still unmet.

2026-12-08 (kw): the stop is located on the **consuming** side and measured, and the trap that hid it is fixed.
`mprotect(PROT_NONE)` on a probe page removed read as well as execute, so host-side reads of a page that runs
every frame faulted into the code-count resume path and killed the run with exit 139; arming now uses
`PROT_READ` and the SIGTRAP handler no longer depends on the shared step flag. With that fixed, `0x352514`
(the `+0x1c=1, +0x20=6` store) measures **0 hits** instead of dying, and the two runs that matter are now
measured together: the state-2 body calls `0x403520e0(ctl)` every frame, and `0x403520e0` is **entered 8/8**
with `rdi` = the controller, returning at `0x40351d86`. It returns immediately because its first act is
`0x403353a0([ctl+0x68])`, which is literally `return [p] != 0`, and the probe now prints that record:
`[[ctl+0x68]] = 0`, `[+0x10] = 0`, `[+0x18] = 0`, `open = 0`. Only `0x40336760` (=2, type-`0x1c` branch
`0x403513f0`) and `0x403367e0` (=1, type-`0x1f` branch `0x40351421`) ever make that dword nonzero, and the
posters of those types (`0x304fa0`, `0x305090`) were measured at zero hits with no import anywhere on their
path — so this is a closed guest loop, not an HLE gap. One recorded claim is superseded: an object with the
producers' field layout *is* constructed (`0x402e5700`, two instances from `0x40348fef`), with `+0x180`
initialised to 0 and never set; whether it is the posters' own class is not proven. M3's exit criterion is
unchanged and still unmet.

2026-12-08 (kx): the producer chain is walked to its root and counted at every link. The class *is*
constructed (`0x403004c0`, 1 hit) and *is* started by the app (`0x4017a0a0`, 1 hit, slot `+0x48`); every other
entry the app has into it measures 0 (`+0x30` 0, `+0x38` 0, `+0x40` 0, `+0x28` 0). The gate pointer
`[obj+0x180]` has exactly one writer, `0x40300e80` (producer slot `+0x30`), whose only caller is
`0x4017a180` AppStateChanged — 0 hits, one RELA reference (`0x40c1ef88`, an app vtable slot), no direct call.
Its call site `0x4039df5b` is guarded by `cmp esi,edx`, `esi` from `sceSystemServiceGetStatus[+5]`
(foreground -> 1, background -> 3) and `edx` from `[app+0x914]`, initialised to 1 and otherwise written only
by the params applier `0x40220740`, which also measures 0. The app state is therefore a constant and the
state-change virtual can never fire. The only host lever on that comparison is the background byte, and
reporting background for a focused window would be a fabricated transition, so it stays 0. M3's exit
criterion is unmet and the next measurement is `0x40220740`'s callers.

2026-12-08 (ky): the `(kx)` vtable claim was tested rather than trusted, and it survives — but only through the
constructor, not through the runtime path I had reached for. The app's own ctor stores `0x40c1ebb0` into
`[app]` (`0x40176a0c`, from `lea rax,#0x40c1eba0; lea rcx,[rax+0x10]`), RELA shows `0x40c1eba8` is the
complete-object-locator slot holding `0x40c1f090` and `0x40c1ebb0` the first real entry, and
`0x40c1ef88 - 0x40c1ebb0 = 0x3d8` with `0x40c1ef88 -> 0x4017a180`. The live check I attempted was refuted:
`[ctl+0x68]+8` is not the app (`vt` heap, `[+0x3d8]=0`, `[+0xa98]=0x4`), so that probe was deleted instead of
being quoted. One level up on the app-state path, `0x40220740` (the only other writer of `[app+0x914]`) has a
single caller, `0x40220417`, gated by `arg != 0 && [arg+0x270] != 0`, and it measures 0 hits. Both writers of
`[app+0x914]` are therefore unreachable in this run; M3 still unmet, next measurement is the params hand-off
above `0x40220417`.

2026-12-08 (kz): the app-state hand-off is **disproved, not assumed**: `0x40220740`'s only caller
`0x40220417` sits in the virtual initialiser `0x40220310` (slot `+0x100` of vtables `0x40c23040` /
`0x40c26b40`), and both of those classes' constructors (`0x401f2807`, `0x4021c458`, `0x4021cc71`) measure **0
hits** — no instance ever exists to carry a descriptor with a `+0x270` record, so `[app+0x914]` is never
written a second time. With that closed, the pass moved to the one unimplemented import left in a normal run:
`libSceAudioOut 0xB35FFFB84F66045C`, which fpPS4 and GPCS4 both name `sceAudioOutClose` (our fallback table
had it labelled `sceAudioOutOutputs` — wrong, and that label had shaped the earlier audio notes).
`sceAudioOutClose` is now implemented with real port-release semantics, exports go 296 -> 297, and a new
deterministic test pins the lifetime (`ctest` 10/10). The audio path's remaining gap is a real device sink:
`sceAudioOutOutputs` is paced but the mixed output is discarded.

2026-12-08 (la): audio is proven real at the source and consumed by a real sink. A flag-gated sink
(`P2_AUDIO_WAV`) now takes every buffer the port accepts and writes it as canonical WAV: the guest sends
8-channel 32-bit float at 48000 Hz, channels 0/1 carry the music (peak 0.814078, RMS 0.011423 over 21.64 s)
and channels 2..7 are exactly zero; the first non-zero frame lands at 16.383 s, which is why one capture was
all zeros. The port pacing is untouched. A new test for the format table caught a real width bug (format 6 is
16-bit, not float). `ctest` is 10/10 and two plain runs measure 57.8/58.1 flips/s with draws at the top of
their recorded range. Not yet done: the sink writes a file, it does not open a device, so the game is still
inaudible.

2026-12-08 (lb): audio reaches a real device. ALSA (via `dlopen`, `P2_AUDIO_DEVICE=alsa`) opens this host's
`USB Audio Device` at 48000 Hz, 2 ch, S16_LE with a 4800-frame buffer; the guest's 8-channel float buffers
are downmixed from channels 0/1 into interleaved stereo and written with the normal blocking path while the
port pacing is untouched. The evidence run submitted 958,720 frames and the device accepted 958,720 in 955
writes (19.973 s, peak 0.814095, 0 underruns, 0 failed writes, drain ok); two more device runs measured
19.899 s and 20.000 s clean, and flips stayed at 58.9/59.3/s against 58.9/58.2/s for plain runs. A shutdown
race (EIO on a closed handle) was found by the first run and fixed with a writer mutex. WAV capture keeps
working as the offline artifact. Audibility itself is not verifiable in-process: what is proven is that the
enumerated device accepted every submitted frame.
Acceptance re-runs after two shutdown defects (artifact reopened and truncated by a late buffer; device and
capture counts drifting apart while one finalised) now agree exactly: 960,000 submitted = 960,000 played
(20.000 s) and 960,768 = 960,768 (20.016 s), 0 underruns, 0 failed writes, drain ok, artifacts self-consistent,
flips 58.5/59.4 with audio and 59.4 without.
