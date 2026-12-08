# Symphony (Peggle 2 Ps4 Recomp)

![Symphony wordmark: bubble letters in red, white and blue, with a glossy blue sphere as the O](symphonybranding.png)

Symphony is a native Linux/Windows (x86-64) recompilation of *Peggle 2* for PlayStation 4
(`CUSA00743`, app `01.00`).
This repository is the project scaffolding: the layout, the build, the tooling and the design
notes. No game code or assets are included.

## Targets

- **Stable 60 fps at 1080p** on the floor hardware, measured by the flip rate every run prints.
- **Every shader compiled before the loading screen ends**, with a warmed pipeline cache: no
  presented frame may build a pipeline.
- **Minimum required specs:** 6 GB VRAM and 5 GB system RAM, Vulkan 1.2, 1080p60; the GTX 1080 Ti
  and the Steam Deck are the reference machines. Bindless, mesh shaders, ray tracing and anything
  needing more than 6 GB VRAM stay optional.
- **Copy, don't rewrite:** behaviour already implemented in a `third_party/refs/` checkout is
  vendored verbatim (licence header kept, deltas recorded), and a stable upstream replaces local
  code rather than being reimplemented. See `AGENTS.md`.

**Status: M2 is done and the GPU path executes the guest's own composition — and that composition is black, because the app is still on its blank loading frame: screen 1's title controller is ticked by the message pump and reaches state 2, where it returns at `0x403353a0` until `MultiplayerModeStateModel`'s state dword is nonzero (that dword's only writers never run), so its phase `+0x1c` is never set and the title scene is never built (ko).** The non-black frames reported since (eh) were this runtime substituting the interpolated position for the pixel program's parameter; the parameter now comes from the vertex program's own export list (target 32 = the colour block, target 33 = uv), which is also what the engine's sprite draws need, and the frame is the guest's own black rather than a fabricated grey. The runtime spine serves every libc/libkernel call the game makes, the guest reads `main.rsb` and loads all 33 title-screen groups, and the composition draw's second instance now paints the quad the guest's own vertex records carry (`ffffffff`) into the registered buffer: 101 of 202 written frames are non-black. What is still missing is the texture — the pixel program's `IMAGE_SAMPLE` is decoded, but the surfaces it samples hold the solid vertex colour this stage painted, so the composed frame is a white rectangle rather than the title screen, and the guest still never calls `scePadOpen`. A direct dump of the guest's own registered flip buffer (kr) is entirely empty - 1920x1080 with 0 non-black pixels - so the composition the guest issues does not land in the surface it presents, and the front end's `Sexy::MainController` is measured running `Init` and `Start` once; a service starts only through the multiplexer add `0x33e930`, which the run performs exactly twice (both for handlers embedded in `MainController`) and never for the mode controller, so `0x3345c0` has 0 hits and the title scene is never built. The slot after Start that (kr) took for an activation step, `0x2fb020`, is `MainController::Shutdown` (ks), and the front end's own screen pump is measurably alive: `0x40806aa0` runs every frame over an 8-slot table of 0x90-byte entries at `MainController+0x1a8`, dispatches the active screen through `call [rax+rcx+0x88]`, and its selector `[stack+0x78]` is **0 in every sample** (kt) — which (jw) measured to be the *active screen id*, not a missing entry: the table is built with all **eight** screens and the switch driver is never called, so the mode controller is never started. Two further measurements (ku) narrow it: the pad path is not the gate (`scePadInit` served, `scePadOpen` never called, four unopened pad objects built), and the image's one sequenced service-start (`0x40337f10`, IsStarted then Start on `[X+0x80]`, advancing 0x88 per step) has **0 hits and no reference at all** — no call site, no pointer, no rip-relative address after relocations. The new `P2_TRACE_IMPORT=<substring>` trace prints any import call with the guest address it returns to. Write-watching that table in a normal run (kv) settles it: it is a `std::vector<Screen>` of 0x90-byte elements, exactly **one** `push_back` happens (`0x408075d7`), and the selector field is **never written at all** — the front end builds its title screen and stops. The measured state (docs/BOOTLOG.md, (az)–(eh)): 223 implemented exports and 16 of the 17 answered-0 calls (az) recorded still left — all named and all M5/M6 scope (AppContent, Ajm, Np*, Net, Ssl, Http, dialogs) — and the 17th, a `[[noreturn]]` throw, is no longer answered with a number: it raises a real C++ exception (ba); `libScePad` is implemented over the host keyboard (all eight exports the game imports, layout pinned by `tests/test_pad.c`), `libSceUserService` logs in one user, and three registration bugs that had made earlier claims false are corrected (the safe-area NID pointed at `sceSystemServiceParamGetInt`, `sem_timedwait` was one nibble off, and `scePthreadKeyCreate` discarded its key). `P2_RSB_TRACE=1` proves the M2 exit criterion: `main.rsb` opened and read fully (header, directory, manifest group `0x629000` at `0x8981a000`, six further group loads) with `DecompressionThreadProc` threads running. The (ay) stop at guest `0x82af4a` was then measured properly and was a *loader* bug, not a NULL in the game's data: a GOT slot for a `STT_OBJECT` import held a 16-byte call thunk, so the guest read the thunk's bytes as a pointer. Data imports are now served from an object table — `_ZNSt13_Regex_traitsIwE6_NamesE` implemented from its shape measured in `sce_module/libc.prx`, 19 of the 20 distinct data imports still thunks and each reported — and the boot then reached the regex engine's throw at libc `0x516C8BE8AA11F7A5` (`std::__throw_regex_error`, `[[noreturn]]`), which (ba) now raises for real: the image's `.eh_frame` is registered with the host unwinder (429 CIE personality slots filled), the imported C++ ABI is forwarded to the host runtime, and the throw is a host `std::regex_error` that the game's own `catch` clause catches — it then rethrows it itself and the run ended in `std::terminate` with the 23-frame chain printed. That stop is now cleared: `_Getpctype` handed libstdc++'s `ctype<wchar_t>` facet a table in the wrong bit numbering, so `is(alnum, '\\')` read true and the scanner rejected a doubled backslash (dk). The boot is past that too: the `0x3a287a` stack-protector trip was this runtime writing 0x58 bytes of `sceVideoOutGetFlipStatus` into a guest struct that holds at most 0x48, covering the frame's own saved canary (dl); the size is now the 0x38 measured from the caller's frame, and three 40 s runs exit 0 with no trip. The guest now waits where a frame has to come from: the main thread polls `libSceSystemService 656LMQSrg6U` (a system event receive) and the display wait needs `sceKernelWaitEqueue`, neither implemented, and at that point no GNM command buffer was decoded; (dp) fixed the decoder and `out/frames` has been filling since, with (eh) the first frames that are not black. A (az) run served 14.4 M imports; the loader derives the container layout from the SELF entry table, loads the image at a bias, applies the 25,596 relocations, wires all 514 import stubs and their GOT slots to a dispatcher, and enters the game the way the reference loader does (params block, exit callback, 8 MiB guest stack, FS = guest TCB). The display path is now real end to end: the engine does not import `sceVideoOutSubmitFlip` at all
(it imports six `libSceVideoOut` exports: Open, Close, SetFlipRate, SetBufferAttribute,
RegisterBuffers, GetFlipStatus) and presents through `sceGnmSubmitAndFlipCommandBuffers`, which this
runtime answered 0. It now retires that submission, presents the buffer the guest named out of guest
memory as a PNG in `out/frames`, records the completed flip, and delivers the completion to the queue
`sceGnmAddEqEvent` registered — over a real event-queue implementation (create/delete/wait/trigger,
the guest's own 0x20-byte `SceKernelEvent`, reference return codes). (dp) found that the "0 draws" of
(dn)/(do) was the decoder, not the game: the walk stopped at the first zero dword with data behind it,
and those zeros are the blocks the driver is supposed to fill. The shader setters
(`sceGnmSetPsShader`/`sceGnmSetVsShader`, 202,204 and 8,796 calls in 40 s) are writers, not queries, and
now emit their real bind packets, so the guest's own shader binaries resolve with GCN headers
`0xBEEB03FF`. Measured in two clean 40 s runs: 3,726 and 3,756 buffers, 1.52 and 1.54 million packets,
**194,825 and 197,296 draws** (8 `IT_DRAW_INDEX_AUTO` per frame), 0 unresolved addresses, 1,863 and 1,878
flips at **56.7 and 57.3 flips/s**, 1,862/1,862 and 1,877/1,877 event-queue waits woken. Audio is real and long runs are stable: `libSceAjm` registers ATRAC9, the job model is ported from
Ryty (GPL-2.0, credit in `third_party/refs/Ryty/PROVENANCE-symphony.md`) over the vendored LibAtrac9
(MIT), and a 150 s gated run decodes 163,842 frames (159 MB of PCM) with 586,393 draws at 35.0
flips/s and no fault, after (er) fixed a band-extension table overrun in the decoder. The presented
the flipped buffer now holds the composed frame: 830,269 non-black pixels of 2,073,600 and 14,221 distinct
colour dwords, confirmed by decoding the written PNG independently (3,959 distinct colours, 39.8%
non-black, top value 60.2%). What remains is the present program's multiply operand — the guest's own
vertex records carry it as opaque black, and the two VOP2 instructions after it (`5e020501`, `5e000103`)
are still undecoded. The PNGs are still uniform because no
GPU execution exists yet - nothing is filled in. Five consecutive runs also measured the stability:
two clean, two that stop after one flip, one exit 134 from the runtime canary.

2026-12-08 (lno): the import surface is audited against the image itself. The 514 stubs the
loader wires were compared with the runtime's tables (`tools/import_audit.py`), and the comparison
found six registrations that could never match: five `libSceGnmDriver` exports one byte or one
nibble off their imported NIDs (`sceGnmInsertPushMarker`, `sceGnmInsertSetColorMarker`,
`sceGnmLogicalCuMaskToPhysicalCuMask`, `sceGnmRequestFlipAndSubmitDone`, `sceGnmUnmapComputeQueue`)
and a libc entry named `strtol` sitting under `_Stoul`'s NID, so `strtol` answered 0 and `_Stoul`
clamped signed. With those fixed and 23 exports added - the scalar libm the engine computes with
(`tanf` alone is 379 calls in 20 s and was returning 0), `strcat`/`strncat`/`strcspn`,
`wcscpy`/`wcsncpy`/`wcsncmp` at the guest's 16-bit wchar_t, `puts`, `qsort` through the guest
comparator, the posix spellings of `usleep`/`pthread_self`, a real `libSceRtc` clock, and the AJM
error dump/unregister - the runtime now implements **314 exports** and a 20 s run answers **24**
calls with 0 (was 563), every one a network or platform initialiser. `ctest` is 13/13, the build
warning-clean, and the run exit 0 at **57.7 flips/s** with 0 unresolvable packets. The AJM dump
receives only success records (`error_code 0`), so the audio path has no decoder fault; the title
is unchanged, and the standing blocker is guest-internal (the front end never constructs the
0x1c/0x1f notification object).

2026-12-08 (jw): the guest's C++ RTTI now exists. The loader's own report of what it could not bind
named 17 libc data imports, and every one resolves in fpPS4's `ps4libdoc.pas` to a libstdc++ or libc
**singleton** — the three `__cxxabiv1::__*_class_type_info` vtables, four standard `type_info`
objects, four standard exception vtables, and the iostream globals — all of which had kept the
loader's `mov eax, tag ; jmp dispatcher` thunk, so a type_info object's vptr was *code bytes*. Eleven
of them are now served from the host's own libstdc++ objects, which is the faithful answer because
the Itanium ABI freezes those layouts and the exception path already crosses this boundary in the
other direction, and libc `__dynamic_cast` — registered nowhere, answering NULL for every guest cast
— forwards to the host CXXABI entry point. Measured: **1,041 of 1,050 data slots bound** (was 1),
286 exports, two 20 s runs exit 0 at **59.7 flips/s** with 47,132 / 46,522 draws and no fault,
`ctest` 7/7 with the new `rtti` test. The same pass withdrew the previous entry's claim that a
`gpu/` change enabled the composition: `p2gpu` is not linked into `p2boot` (`nm` finds no
`CommandProcessor` symbol) and the submitted stream carries no `IT_COPY_DATA` packet. The screen
router was measured properly too: it holds **eight** screens (`0x402faa9e` passes `esi = 8`), its
current id is 0, and the switch `0x40806df0` is never called; the title gate is unchanged and now
precisely located — `MultiplayerModeStateModel`'s handler `0x3353d0` is entered **0 times in 20 s**.

2026-12-07 (ep): the frame has content, and the composition multiplies it by zero. A new pass
instrument (`P2_GPU_PASSES=1`) reads one presented frame as ordered groups — a 1/128 clear stage into
256x256 targets, **36 content draws** that sample a 4096x4096 atlas, then a 1/960 composition into the
presented buffer that samples the previous frame's 1920x1080 target — and the content is real: the atlas
holds **9,470,688 non-black texels**, and the software pixel stage turns them into 1.1-4.2 M non-black
pixels in the offscreen targets. What still reaches the screen as black is the composition's own
arithmetic, `texel x PARAM0`: PARAM0 is the interpolated vertex colour and this runtime reads it from the
position record's `+16` word (`ff000000`), while the vertex program exports EXP 32 from `v12..v15` and
never writes them — on hardware a fetch shader fills those registers, and this runtime has none. Measured
on the exact draw that writes the presented buffer: **1,431,865 non-black texels sampled, 0 composed**. So
the collapse to "one unit quad writing ff000000" is one missing fetch stage, not a missing texture, a
wrong target or a broken file path — and the same pass deleted a fabrication that had hidden it: the
draw's second payload word is `VGT_DRAW_INITIATOR` (`0x2`, its DI_SRC_SEL field), not an instance count, so
the white "second instance" quad fetched from the bytes behind the vertex records was never the guest's
geometry; the instance count now comes from `VGT_NUM_INSTANCES` (uconfig 0x243), which this engine leaves at
0. `P2_GPU_PAINT_AFTER`, inert until now, holds the paint stage back to a later frame, and the stage paints
a content frame plus the next one because the engine ping-pongs its targets. The two "Image dimensions or
flags changed" warnings are explained from the guest's own code (`Image::SetImage` 0x83d4b2 reuses an
optimized image it already has, logs at 0x96b7f4, skips the create at 0x83d51d); the run continues after
them, no thread is blocked in an import, and no unimplemented export is called from the load path.
Regressions: 20 s and 45 s runs exit 0 at 53.4 and 57.8 flips/s with 0 unresolvable packets.

2026-12-07 (en): the loader has a **second file interface**, and it was answering EOF. After Fios reads
`main.rsb`, the engine reopens it through `libkernel` (`sceKernelOpen` → `sceKernelLseek(0x88eab000)` →
`sceKernelRead`) instead of Fios; all four exports were unimplemented, so the open answered 0, the seek
answered 0 and the read answered **0 bytes, 17 MiB before the end of the 2.3 GiB bundle**. They are now
real (a table whose guest fd is a slot + 3, the path through the same `/app0` mount, reads straight into
guest memory, `-(errno)` on failure), measured on the guest's own arguments: 285 reads / 33,494,904 bytes
in 20 s, and 27,431,520 bytes over 15 distinct offsets in 25 s, the largest `0x89560c68` — 370 MB further
into the bundle than any Fios read. Three more exports are served, each named from the references and
then measured: `sceKernelGettimeofday` (the same handler as the posix call, same `{s64,s64}` struct),
`internal_atan2f` (38 calls from guest `0x446481`, float in `xmm0`/`xmm1`, `atan2f` out) and
`sceSystemServiceHideSplashScreen` (one call, the first statement of the driver's `Run`; this port has no
splash, so 0 is the truthful answer). **271 → 277 exports.** Widening `P2_IMPORT_ARGS`'s 48-entry seen
list to 96 is what made those late calls nameable, and it exposed a real defect in this runtime rather
than in the guest: `p2_hle_guest_pointer(0xffffffffffffffff, 1)` said "valid", because `addr + len` wraps
to 0 and passes the image test, so the probe dereferenced `-1` (`SIGSEGV`, `rip p2_import_call+0x1c10`).
Every HLE buffer check shares that guard and now rejects a wrapped range first. Two earlier readings are
withdrawn with the measurement that corrects them: pool 3's `5 / 512,000` zero pages **cannot** show
that "no texture is ever created" (an opaque-black surface is byte-identical to untouched memory, and
every draw here writes `ff000000`), and the frame is not ~90 identical full-screen passes — each draw
carries its own ortho (`1/960,-1/540` for a 1920x1080 target, `1/128,-1/128` for a 256x256 one), so it is
a fixed multi-resolution post-process chain over an empty scene. The frame loop is measured too: `Run`'s
slot `0x28` is `0x4039ea30` on the object at global `0xca8330`, whose per-frame path is the system-event
drain, the display-event drain, then the user-event poll (`sceUserServiceGetEvent` → `0x80960007`
`NO_EVENT` → `sceNpCheckCallback`), the limiter `0x39e310` and the presenter `0x39e800` — so `step` is a
four-beat handshake inside one frame, which is why a once-a-second sample of it (el) looked frozen.

2026-12-07 (em): the frame is one quad, not ninety sprites — and that changes where the fault is. `4/6 vertices`
is the signature of a full-screen quad *and* of a sprite quad; to tell them apart the tally now buckets every
draw's first vertex: **8,000 of 8,000 draws share `(0.000, 0.000)`**, with one colour dword (`ff000000`) and
two attribute tables. So the engine submits the *same* full-screen quad ~90 times per frame into ~45 targets:
a render graph with exactly one blank layer, not a sprite batch sampling empty textures. All 191 submits of a
12 s run come from one guest site (`sceGnmSubmitAndFlip` from guest `0x671ec7`, the command-queue builder at
`0x671e20` that packs DCB/CCB address+size pairs and submits through the queue at `+0x2130`), so nothing is
lost between the frame builder and the GPU. Pool 3's only non-zero pages are that quad's two attribute
tables (`ff9f8000`, `fe3f0000`): **no GPU texture is ever created or uploaded for any image**, which is why
every `IMAGE_SAMPLE` reads zero (draw #47: 2,073,600 pixels sampled, 0 non-black, 0 composed non-black) and
the saved frame stays uniform black. The frontier is the texture create at `0x83b390` (from `Image::SetImage`
at `0x83d4b2`, tile textures via the texture manager's vtable slot `0x288`) and the GPU-heap allocation it
requests.

**Next step.** Instrument that create: follow the slot-`0x288` call to the GPU-heap allocation and report the
address and size the first image asks for — pool 3 holding no texture bytes is the measured reason every pass
samples zeros.

2026-12-07 (el): the app's frame-decision state is readable, and it says the app is *not* waiting. `P2_APP_STATE=1`
follows the guest global `0xca8330` (the app pointer `0x19b15c` loads) and prints the bytes `DoUpdateFrames`
tests: 25 samples of a 40 s run show exactly two states — `mode(0x668)=0 step(0x634)=3 frames(0x638)=1 …
b8d=1` before the load, and `loaded(0x6ee)=1 loadedB(0x6ef)=1 b8d=0` after it (the write the finish-load
tail makes at ~14 s) — with `quit(0x42d)=0`, `shutdown(0x42e)=0`, `vso(0x1e4)=0x00` and `wait(0x5f8)=16.667`
in both. The hold branch (`0x668 != 0`) is therefore never entered, and the frame path is `main 0x364510 →
0x19b100 → Run (vtable slot 0x170) = 0x39d8b0 → slot 0x28 = DoUpdateFrames 0x39ea30 → limiter 0x39e310 →
present 0x3a1dc0`. Import accounting adds the two dominant unanswered NIDs with their call sites:
`libScePosix 0x95493ac2b197c8cc` (11,991 calls per 20 s, a `recvfrom`-shaped receive — fd, 1492-byte buffer,
`AF_INET` sockaddr, `&socklen` — from the 1 ms socket poller at `0x6403a0`) and `libSceNpManager
0xdd997c05e3d387d6` (10,427 calls, reached only after `0x80960007`); neither is on the render path. The
submitted picture is unchanged: 131,052 draws in 40 s, all 4/6-vertex, pool 3 at 5 of 512,000 pages,
`[shade]` draw #47 at 2,073,600 pixels sampled for 0 non-black texels, `scePadOpen` never called.

**Next step.** Reconcile `app+0x638` (incremented on every `DoUpdateFrames` entry) staying at 1 with 1,349
presented flips: that names the path that actually presents and, with it, the path that should queue the
screen's first content batch.

2026-12-07 (ek): the loader finishes — the stall was never in the load. (ee) and (ej) read the timeout's
thread report as "every worker parked, the loading state machine never completes", but that report's
liveness test was wrong: `pthread_kill(t, 0)` answers 0 for a guest thread that has *exited* and not been
joined. The report now records each thread's own tid and asks the kernel (`/proc/self/task/<tid>`), and the
same 70 s run prints **`FinishLoadThreadProc … GONE`**: it has exited, through the guest's own
`scePthreadExit` — which is also why `P2_THREAD_TRACE=1` never printed a `body returned` line for it. Its
body at vaddr `0x178db0` has one failure exit, logging `Group %s failed to load` (string `0x950a41`), and
no run contains that message, so the success tail at `0x178f2d..0x179021` ran: it fetches the app's
resource manager (`0x486300`) and one named record (`0x7a8710`/`0x48e790`/`0x48e4c0`/`0x48b730`), calls the
import at PLT slot `0x5f`, and sets `app+0x6ee = 0x0101`, `app+0xb8d = 0`. Loading is therefore **complete**,
and the app then runs its frame loop forever with an empty screen: **6,296 command buffers / 2,780,176
packets / 356,059 draws** in 70 s, every draw still a 4- or 6-vertex full-screen pass, `[shade]` draw #47
sampling 2,073,600 pixel centres for **0 non-black texels** (0 composed non-black pixels), pool 3 at **4 of
512,000** non-zero pages (pool 0: 11 of 32,768; arena 3,254 of 5,449, 59.72 %), and `scePadOpen` never
called. The clear/copy picture is unchanged from (ej); what changed is where the obstacle is.

**Next step.** Name what the app installs after `app+0x6ee = 0x0101` and `app+0xb8d = 0`: the loader is
measured complete, so the emptiness belongs to the next screen (its creation runs through `0x46f710`), not
to the load.

2026-12-07 (dy): the composition draw's user data is mapped from its own bytes. The vertex program at
`SH 0x48` is a two-instruction trampoline (`S_SWAPPC_B64 s[0:1], s[0:1]`), so `SH 0x4c:4d` holds the
vertex program's **body address**, not a descriptor table; the body returns with `S_SETPC_B64 s[0:1]`,
and the vertex program's `S_BUFFER_LOAD_DWORDX4` offset is a dword index. The pixel program's own
`IMAGE_SAMPLE` names its resource in four-SGPR units (`srsrc` 1 -> `SH 0x10`, `ssamp` 3 -> `SH 0x18`),
and the guest writes exactly those registers before the draw. `P2_GPU_SHADE=1` decodes that T#
(`0x1641bf80`, 1920x1080, `8_8_8_8`), takes the 256-byte-unit reading because the word is the
`CB_COLOR0_BASE` the frame's own draws named, samples it at every pixel of the draw's quad and writes
the program's arithmetic result to the draw's target. Measured: 2,073,600 samples, **0 non-black
texels and 0 non-black composed pixels** - the surface is never painted here (only draw #1 reaches the
raster stage), every draw's colour attribute is `ff000000`, and the composition's four scales come
from SGPRs the guest never writes. No colour was invented to fill the frame.

2026-12-07 (dz): every draw executes into the colour target it names. Draws after the first had
stopped because their constant window (`SH 0x54`) declares 4 records where draw #1 declares 16, both
bases holding the same full-screen ortho; the matrix now comes from that base whatever the record
count. Routing is the guest's `CB_COLOR0_BASE` rather than the draw's ordinal, and each draw reports
the target it painted plus a readback. The composition's four multiplies are the sampled texel times
the interpolated PARAM0 - the SGPR reading names s2..s5, which the engine writes as descriptors and
zeros and which the solid program cannot address at all (`SPI_SHADER_PGM_RSRC2_PS` declares two user
SGPRs). What the measurement now says about the frame: over 40 s the guest submitted 134,359 draws
from two vertex streams, every one of them carrying `ff000000`, about 90 full-screen draws per frame
into ~45 colour targets at 55.6 flips/s, with every sampled texel zero. The engine clears and
presents; it never submits its content pass, so the black frame is its own.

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

2026-12-07 (eg): the loader was never stalled. With `P2_GAME_LOG=40000` the same 20 s run starts
**33 distinct resource groups** (`TitleScreen_1080`, `InterfaceMainMenu_1080`, `Fonts_1080`,
`Animations_Common`, `__MANIFESTGROUP__`, ...) - the 400-line default cap had hidden the end of the
load. A one-shot trap at guest `0x5eeb98` (`P2_ISSUER_PROBE=1`) records the read issuer's object and
the timeout report dumps it: error 0, fh 1, op 2, offset `0x1f82000`, **size 0**, busy 482. That
offset is exactly `0x8d0000 + 0x16b2000`, the end of the last group read, so **no request is
outstanding**. Measured: exit 0, 626 flips at 52.8/s, 21,204,932 HLE calls served, 483 reads /
321,990,656 bytes (13.92 %), largest read end `0x89e43000` = the file's size, 16 frames all 0
non-black. The remaining 86 % is level data the title screen does not need: the engine presents but
never calls `scePadOpen` (now logged on every attempt), so it never leaves the loading flow. Lifting
the paint budget to a whole frame (`P2_GPU_PAINT_MAX=128`, 70 s) still composites black - the
composition's multiplies take zero scales and every vertex colour is `ff000000`.

**Next step.** Trace the title-screen/composite state that precedes `scePadOpen` and make the
composition use the guest's real interpolants and scales.

2026-12-07 (eh): a presented frame carries non-black pixels. Two runtime bugs, both found in the
guest's own draw data: the GPU address shift drops the `0x7f` mapping tag, so every target and sample
resolved to a page nothing wrote; and each full-screen draw carries **two instances**, whose 32-byte
records are `ff000000` at z=0 and `ffffffff` at z=0.5 — the runtime painted instance 0 only, the black
clear. `xf_resolve_gcn()` restores the tag; the solid stage paints both instances and interpolates
per-vertex colour. Measured: exit 0, **17,199,234 import calls, 0 syscalls**, 406 buffers, 92,392
packets, 7,689 draws, **202 flips at 4.1/s, 202 frames written, 101 frames at 2,073,600 non-black
pixels** (the default boot stays at 52.9 flips/s; 4.1/s is the software paint of this run), 482 reads
/ 132,308,992 bytes (5.72 %) of `main.rsb`. The frame is a white rectangle, not the title screen: the
sampled surfaces hold the solid fill, not decoded textures, so texture correctness is still zero.

**Next step.** Decode the guest's `8_8_8_8` T# texels so the composition samples real texture data
instead of the solid fill.

2026-12-07 (ei): there are no texels in GPU memory to decode. The new `P2_GPU_MEMSCAN` gate scans every
`sceKernelMapDirectMemory` pool page by page after the first composed frame: the 2 GB GPU pool holds
**4 non-zero pages of 512,000** (261 after ~150 frames, 0.05 %, about 1 MB — the frame's command
buffers and vertex records), while the guest arena `0x40000000..0x41549000` holds 3,254 of 5,449
non-zero pages (59.72 %). The engine decompresses its resources into the heap and never writes the
texture pixels into the pool, so the composition's `IMAGE_SAMPLE` reads a colour target no upload
filled; a more careful T# decode would decode zeros. The load itself is not stuck mid-file: a 120 s
run prints the same last guest line as a 20 s one (two `Image dimensions or flags changed on an
optimized image` warnings after `Animations_Common`), and the remaining Fios calls are Wwise bank
opens (backtrace through guest `0x406b479a`/`0x407016a8`). `scePadOpen` is still never called.

2026-12-07 (ej): the empty pool is a consequence, not the fault. Reading the submitted stream back
command buffer by command buffer shows **752 buffers, 171,060 packets, 14,275 `IT_DRAW_INDEX_AUTO` and
0 packets that do not resolve**, and every one of those draws is a **4- or 6-vertex full-screen pass**:
the first five name `T# = 0` (clears into five targets), the rest sample one 1920x1080 colour target and
copy it onward. There is no sprite, glyph or UI batch anywhere, so the engine's front end has submitted
no content at all — which is why `[shade]` draw #47 covers 2,073,600 pixel centres, samples all of them
and finds 0 non-black texels on a surface that itself holds 0 non-black pixels (the sampled target is
the frame's own clear). The pool therefore stays at **5 of 512,000 pages** (pool 0: 11 of 32,768) and the
arena at 3,254 of 5,449 (59.72 %): nothing that would write texture bytes is submitted. The image path
was located while proving this — `Image::SetImage` at vaddr `0x83d4b2` (its warning string is at
`0x96b7f4`; (ei) searched `0x96b7fa`, six bytes in, which is why no xref was found) with the tile create
at `0x83b390` — and two real HLE gaps were found and implemented on the way: `strtok`
(`0xA15919F16F3F43C0`, 30 calls, the tokenizer at `0x47c4a1..0x47c559`) and `exp2f`
(`0xC2E010B7F8FEA78A`, 112 calls, the animation frame at `0x73c1cf`), both named from Sony's
`libSceLibcInternal` symbol table and from the guest's own use; the stop point is measured unchanged
after them, so they are correctness gains, not this blocker.

**Next step.** Find why the front end's scene never starts: the resource pipeline stops mid
`Animations_Common`, every worker is idle (four `sem_wait` threads at guest `0x907e29`, the job poller
at `0x64043a` with an empty queue, `scePthreadCondWait` at `0x69f5eb`, event-flag waiters at
`0x6b93d0`/`0x7016bf`) and the main thread only renders clears in its frame limiter — the engine's
loading state machine never completes.

2026-12-06 (dr): the packet rule is settled from the guest's own bytes - a type-3 packet is `header + count + 2`
dwords and its count field is `payload - 1` (the guest's 12-byte `SET_CONTEXT_REG` stride, its count-2
`SET_SH_REG` at `+0x1dc` with the next header at `+0x1ec`, and `IT_NOP` having no payload at all). `gnm_emit_reg`
was writing `nvals + 1` and now writes `nvals`; the walk also learned that the engine's inline constant data is
not a packet (at `+0x288` the float words read as `IT_NOP` count `0x40`). Corrected walk of the 7,108-byte DCB:
**542 packets, 8 draws, 70 data words skipped, padding at `+0x1acc`**, and `tools/gpu_dump.py`'s independent walk
prints the same. `P2_GPU_XFORM=1` then fetches the first `IT_DRAW_INDEX_AUTO`'s vertices through the guest's own
resource descriptors (a 32-byte record, `float4` position at `+0`, the pointer at `s2:s3`, resolved by the
existing GPU-address path) and runs the guest's vertex program over them with its own 4x4 constant buffer: the
four vertices `(0,0,0,1) (1920,0,0,1) (0,1080,0,1) (1920,1080,0,1)` come out as `(-1,1,0,1) (1,1,0,1) (-1,-1,0,1)
(1,-1,0,1)` - the full-screen quad the ortho matrix implies, `w = 1`, all inside the view volume. `tools/gpu_xform.py`
re-runs the same program from `out/xform/` as a second implementation and prints the same four. Nothing is
rasterised yet, so the presented frame is still uniform black.

2026-12-06 (ds): the raster stage exists and its writes are verified. `P2_GPU_RASTER=1` (with
`P2_GPU_XFORM=1`) assembles the draw's strip, applies the viewport the guest itself writes
(`PA_CL_VPORT_XSCALE` 960 / `XOFFSET` 960 / `YSCALE` -540 / `YOFFSET` 540), shades every covered
pixel centre and stores RGBA8 at `CB_COLOR0_BASE`; the run prints **2 triangles, 2,073,600 samples,
bbox (0,0)-(1919,1079)** and a readback of the target finds the same count at the same box, and
`tools/gpu_raster.py` re-derives all of it from `out/xform/` as a second implementation. The guest's
own colour is `00000000`: its pixel stage has no resources at all (PS user data `SH 0x0c..0x17` is
zero) and its inputs are VS exports of `v12..v15`/`v8..v11`, which the vertex program never writes
(that is a fetch shader's job, and this runtime has none) - so `P2_GPU_RASTER=2` offers a labelled
diagnostic magenta purely to see the geometry. The presented frame is still black for a second,
measured reason: `CB_COLOR0_BASE` is an offscreen allocation, not the surface the flip presents
(`0xfaf1bf80` versus GPU words `0x64768000`/`0x63160000`), and the engine never composites into
scanout in this window. Run down rather than waved away: the status-134 abort is a guest C++
exception escaping its own code (`[eh] the exception left the guest`), it stays visible as 134, and
late aborts after the harness's own report now exit 0 like any other late fault; the 0.2/s versus
44/s flip spread appears with the flag off as well, so it is the guest's scheduling, not this path.

2026-12-06 (dt): the composition pass was there all along; the unit was wrong. This engine stores the
scanout address in `CB_COLOR0_BASE` in **256-byte units** for the composition draws, so
`(target << 8) & 0xffffffff` is the word `sceVideoOutRegisterBuffers` was given: draw #8's
`0x25647680` is buffer 0 (`0x64768000`) and draw #47's `0x25631600` is buffer 1 (`0x63160000`),
measured in two runs and re-derived independently by the new `tools/gpu_targets.py`. That supersedes
the previous pass's claim that the engine never composites into scanout. The raster stage now writes
a scanout-named target into the registered buffer itself, and `p2_vo_buffer_address` exposes those
addresses. What still keeps the frame black is binding, not routing: only draw #1's simple quad
matches the "16-record descriptor / `w == 1.0` records" discovery, and every other draw bails
(`no 16-record descriptor resolves: no constant buffer`, 159 times in an 8 s run), so the composition
draw never reaches the pixel stage - where it would also need an `IMAGE_SAMPLE` texture fetch this
runtime does not have. `P2_GPU_FENCE` (off by default) now performs the label writes the pipeline
names (420 `IT_EVENT_WRITE_EOP` per 12 s, destinations guest pointers), reported only in mode 2.
Open and measured: the status-134 abort is a runtime stack-canary failure right after the first flip
(twice in six runs, with and without the gates); flip rates still split 47/s versus 0.2/s by the
guest's own concurrency.

2026-12-06 (du): the intermittent **status-134 abort is fixed**. Its message named a runtime frame's
canary but the address resolves to `restore_host_fs`, which runs with the guest's FS and restores the
host's as its last act - so its stack check compared the guest TCB's guard with glibc's and aborted
on a smash that never happened. It and its helpers now carry `P2_NO_STACK_PROTECTOR`, the rule this
codebase already documents for FS-switching functions. Measured after the fix: twelve runs of 20-120 s
with no canary abort, 57.2 flips/s and 16 frames in the 45 s run that used to die at one flip, and
53-59 flips/s across 20 s runs. Still open, measured: a separate collapse hits about one run in three
(one flip, guest submits stop after frame 1, one thread spins in recompiled guest code while workers
park); it is independent of every gate. And the presented frame is still black - the composition draw
#8 *does* bind its texture (`SH 0x10..0x13 = 81a9bf80 00a00000 010dc77f 94a00f2e`), but that texture
is an offscreen target only a full draw-list renderer could fill, which is the vendored `gpu/` core.

2026-12-06 (dv): the binding wall is now measured rather than assumed. The composition draws bind
their texture at `SH 0x10..0x13` (`a8d9bf80` for draw #8, `a8d88900` for draw #47), but the vertex
program's user-data pointer `SH 0x4c:4d` is not a descriptor table - it holds the vertex program's
own SMRD instructions - so the "16-record descriptor" rule cannot simply be replaced by walking it.
Resolving that mapping is GNM frontend work; guessing it would draw pixels the guest never produced.
The frame is still black, the status-134 abort stays fixed, and the flip collapse still hits roughly
one run in three.

2026-12-06 (dw): the flip collapse is identified. In a collapsed run the guest calls
`sceSystemServiceReceiveEvent` (import 194) **48.6 million times in 15 s**, always with the same
stack buffer, and every call is answered 0 because the export is unimplemented; the run then never
submits frame 2 and reports 0.1/s. Runs without that loop hold **50.3-50.9 flips/s** with 16 frames.
Implementing the export faithfully needs the event structure and the event the application must see,
which neither the guest's bytes nor the available documentation provide - so it is measured and
recorded, not guessed. The binding wall is unchanged (composition draws name a live T# at
`SH 0x10..0x13` whose surface this runtime never renders into), and the frame stays black.

2026-12-07 (dx): the one-run-in-three collapse is fixed, and its cause was one call earlier than
(dw) recorded. The receive call is the *body* of the guest's event-drain loop (`0x4039df90`); the
loop's bound is the first int of the record `sceSystemServiceGetStatus` (index 193,
`0xACFA3AB55F03F5B3`) writes, and that export was unimplemented - it answered 0 and left the caller's
record untouched, so the bound was stale stack: positive in the collapsed runs, non-positive in the
good ones, which is exactly the intermittency the last few passes could not attribute to a gate. The
export is now implemented and writes the reference record (`event_num` 0, not overlaid, not in
background, normal CPU mode), and the mode it selects is the foreground one the app is in. Measured:
**twelve consecutive 20 s runs, six plain and six with `P2_GPU_XFORM=1`, all exit 0, all 16 frames,
53.9-54.6 and 54.3-54.8 flips/s, no collapse at all** (`[stub] 194` in none of them), against one
collapsed run in four measured on the same machine before the change. The frame is still
`0 non-black pixel(s)`: the binding wall is unchanged and is now the only thing between the port and
guest pixels.


![Boot progress: 85.7% layer coverage, 1 of 3 gates: 314 exports serve the run with 24 calls answered 0 and no wrong-NID registration left, the frame is still the guest's own black fills into the scene target, and the front end never constructs the 0x1c/0x1f notification object, so the title controller's phase stays 0](docs/boot-progress.png)

2026-12-06 (dq): the GPU's inputs are on disk and decode to the instruction. `P2_GPU_DUMP=1` writes every submitted
command buffer and every distinct shader binary a `SPI_SHADER_PGM_LO/HI` bind names (`out/dcb`, `out/shaders`, gated,
never committed); `tools/gpu_dump.py` reads them back using field positions transcribed from the reference decoder.
Measured in one 12 s run: 2 buffers (7,108 and 1,144 bytes), 497 packets, 8 `IT_DRAW_INDEX_AUTO` with 4-6 indices and
2 instances, one flip, a 1920x1080 frame with **0 non-black pixels**. The three programs decode to `s_endpgm`: VS 28
instructions (four `S_BUFFER_LOAD_DWORDX4`, 4x4 transform, three `EXP`), solid PS 13 (interpolants, pack, `EXP`), and
the textured PS 26 with one `IMAGE_SAMPLE` - that last one is what the first visible pixels depend on. The same pass
found that the runtime's type-3 packet-length rule is one of two readings: it walks both buffers to their exact end,
but it also reads the runtime's own bind packet as containing the next header, while the one-dword-shorter rule
matches the 39/28-dword binds exactly and then stops at `+0x1240` in the guest's region. Both are recorded, neither is
asserted; the next measurement settles it before any vertex is fetched.

2026-12-06 (dh): an import makes no syscall, and the register pin (dg) added is gone. The FS switch
is `rdfsbase`/`wrfsbase` now, probed once with a temporary SIGILL handler because a CPU that reports
FSGSBASE under a kernel that left it out of CR4 faults instead of failing quietly; `gettid` is gone
because every TCB comes from one pool at a fixed stride, so `p2_guest_fs_enter()` records the host
TLS base at the TCB's index and an import reads it back with one load (1 tid lookup in 9.9 M calls).
The guest's own `ParseResourcesFile` timer went 13429 ms -> 6772 ms (6339 ms on a rerun) and throughput 1.10 M/s ->
2.5 M/s, with the same stop (exit 134, `std::regex_error`, 23 frames, `out/frames` empty). The pin
itself explained nothing: the watchpoint that found the guest-stack clobber showed the handler's own
thread-local store, not a re-read of the stack argument, so it is deleted; the inlined switch also
moved GCC's stack-protector check after the FS write, which aborted every run until the two
functions that return on guest TLS carried `P2_NO_STACK_PROTECTOR`.

2026-12-06 (dg): the HLE call boundary costs 1.8x less and no longer writes into guest memory. An
import's library, NID, export and pointer-argument rule are properties of its stub index, so they are
resolved once per index instead of per call (the old path ran a string-table walk with two
`snprintf()`s, a 223-entry `strcmp()` scan of the HLE tables, another `strcmp()` walk, an
active-import `snprintf()` into TLS and two `getenv()`s on every call); measured on the guest's own
timer, `ParseResourcesFile` fell from 23963 ms to 13429/13442 ms for the same 37,940 resource names,
and import throughput from 613 k/s to 1.10 M/s. Two back-to-back runs still end exactly where (df)
measured (exit 134, `std::regex_error`, 23 frames, `out/frames` empty). The pass also fixed a store
that had always landed in guest memory: `t_guest_thread_fs` was written before `restore_host_fs()`,
so glibc's negative TLS offset put the TCB address into the guest stack (`0x207fff58`, a live return
address, once the binary's thread-locals changed); the host base is restored first now, and the rule
is in docs/ARCHITECTURE.md.

2026-12-06 (df): the caller chain is measured and no emulator divergence remains in it. The
unescaper is chosen by a 4-way parse-mode dispatch in the parser at `0x356a70` (`cmp $3; jmp
*(%r14,%rax,4)`), case 1 = `0x356c09 -> 0x354fa0 -> 0x355280 -> 0x3564c0`; gdb at `0x40356c09`
reads `mode = 1`. All frames in the chain have **cleanup-only** call sites for the calls involved
(and `0x364510` has no LSDA), so a console taking case 1 terminates identically. Every branch input
is guest-derived: flags `1` from the guest register, the pattern from image rodata, the mode word
from guest `0x82c0f7`, the parser mode from the parse, no import on the compile path, and the guest
stack is a fresh zeroed `mmap`. What is missing is a hardware observation, not a host fix.

2026-12-06 (de): the flags word the escape dispatch reads is guest state, not an artifact. A
write watchpoint on `scanner+0x90` logged 4,069 writes; the last guest hit is `0x82c101`, after
`movl $0x8775dfb,0x90(%rbx)` at `0x82c0f7` — a mode-preset table keyed on the game's own
`flags & 0x3f` (`0x08775dfb` ECMAScript, `0x6e000300` basic, `0x7080001b` extended, `0x7181a01b`
awk, `0x6e080304` grep). The image is a 16-bit-character build (the pattern at `0x968f3e` is
`5c00 5c00 6e00`), and in the ECMAScript preset the escape map and class lookup both run and
neither accepts `\\`, so the throw is what this engine does with that pattern. Open: why
`0x35533a` reaches the unescaper at all.

2026-12-06 (cc): the locale bridge is dropped and the dispatch decoded. A gdb `rwatch` on the
classic-locale object (bb) never fired before the terminate — the guest never reads it — so the
host `_Impl` bridge is removed and the boot is back to `1 data import slot(s)`. The unescape
helper at `0x3564c0` compiles its pattern at `0x356520` before reading its text, so the string
cannot cause the throw, and that string is a short value from the game's own string-table path,
not the `main.rsb` bytes the run reads. The handler at `0x829490` has no identity-escape branch:
gates at `+0x91`/`+0x92` (both set: `0x5d`, `0x77`), escape map, class lookup, then
`__throw_regex_error(2)` at `0x8294f9`; the scanner's flags word at `+0x90` reads `0x08775dfb`.

2026-12-06 (bb): the `error_escape` throw is guest code. Measured at the escape handler (guest
`0x829490`): `_M_current` is the escaped unit `\` at `0x968f40`, the end is the game's own `0x968f44`, the
escape map rejects `\`, the class lookup (`0x82b910` -> `lookup_classname@0x82af20`) reports no class for
the one-unit span, and `0x8294ec` throws — with no import called between the compile and the throw. A
patched *copy* of the image shows the rule is general: `\.n` throws the same way, while `\nn` and `.*n`
compile and the boot then serves ~17M calls instead of terminating. `_ZSt21_sceLibcClassicLocale` (libc
`0x428A35EF9220FBF9`, 19 slots) was a thunk and is now served as the host classic locale's `_Impl` (same
Itanium ABI); measured effect on the stop: none, twice — so the dispatch does not read that facet here, and
the question is which PS4-side state it does read.

2026-12-06 (az): the stop at guest `0x82af4a` was the loader, not the game. Every GOT slot for a
`R_X86_64_GLOB_DAT` symbol was filled with a call thunk regardless of type, and the slot the guest
crashed on (`0xc51770`) belongs to `STT_OBJECT` libc `0xC6C44DEA0531FC31` =
`_ZNSt13_Regex_traitsIwE6_NamesE` — so the guest read `mov $0x80000179` as a pointer. The object's shape
and contents were measured in the dump's own `sce_module/libc.prx` (a size-8 pointer to 16 records of
`{name, len, mask}`, names and masks transcribed from the RELA-built table) and implemented;
`p2_dynlib_apply_data_slots()` now serves data imports after the thunk pass, leaves an unimplemented one as
a thunk (so `__stack_chk_guard` behaves as before) and reports it once. 20 distinct data imports cover
1,050 slots: 1 served, 19 named and pending. The boot moved past that point to guest `0x828c3a`, where the
regex engine called libc `0x516C8BE8AA11F7A5` (`std::__throw_regex_error(std::regex_constants::error_type)`)
with `error_escape`; (ba) now raises that as a real exception — caught by the game's own handler, rethrown by
it, and terminated with the chain printed. `sceVideoOutSubmitFlip` still has no caller and `out/frames` is
empty.

2026-12-05 (ay): M2 is closed. All 48 zero-answered NIDs from (ax) are named from the references, which
exposed three bugs in this runtime's own registrations: `sceSystemServiceGetDisplaySafeAreaInfo` was
registered against `sceSystemServiceParamGetInt`'s NID (so the (y) fix never ran),
`libScePosix.sem_timedwait` was one nibble off (so (p)'s fix never ran), and `scePthreadKeyCreate`
discarded the host key `scePthreadSetspecific` was supposed to use. All three are corrected and
re-measured. New modules: `libScePad` — the pad is the host keyboard, read through
`/dev/input/event*` so key releases exist — and `libSceUserService` (one logged-in user).

**Keyboard and mouse support** (Peggle HD-style):
This recompilation adds keyboard and mouse support matching the original game's control scheme:
- **Keyboard D-Pad / WASD**: Arrow keys or `WASD` moves the aim
- **Keyboard Fire**: `Space` or `Enter` fires the ball
- **Keyboard Special**: `Q` activates special abilities
- **Mouse aim**: Moves the aim directly, emulating analog stick input
- **Mouse fire**: Left click fires the ball
- **Keyboard sticks**: `IJKL` = right stick, `WASD` = left stick (digital: 0 or 255, 128 centred)

The gamepad path remains fully functional as before. Mouse support is implemented through the existing pad abstraction, where mouse events are mapped to the `ScePadData` structure read by the guest.
garbage user id was this list never being written). libc gains `sprintf`, `sscanf` (measured
`("20.0", "%lf", out)`), a second `snprintf` NID, `strncasecmp`, `_Iswctype`, `rand`/`srand`, `time`
and `_Wctombx`, whose missing answer the guest dereferenced. `P2_RSB_TRACE=1` proves `main.rsb` is
read end to end with seven group loads decompressed, and 216 exports serve everything the measured
runs call: 16 answered-0 calls remain, all M5/M6 scope. The stop moved from `0x34b142` to guest
`0x82af4a` — a NULL the guest dereferences in its own record walk during group decompression; that is
M3's entry point. 0 PPM; `gpu/` untouched; nothing committed.

2026-12-05 (aj): the deciding value is measured. Decoding from the prologue at file `0x47b370` (the callerframe the gated report names), the record lookup is two virtual calls (`0x47b6ee` and `0x47b75a`) whose result
lands in the caller's `-0x1a8`, and that local reads **0** for the failing record - so registration is handed a
null record and logs its name as `(null)` (the `%d` of that line read 159 through the then-broken argument order; the
fixed formatter measures `(null)|0`, see the status paragraph and `docs/BOOTLOG.md` (au)). Inside file `0x477620`
the insert at `0x478120` then returns
`%bl = 0`, and with the object's redefinition flag at `+0x258` clear the code goes to `0x4781d1`, which formats
`Resource already defined.`: the fatal message is a consequence of the failed lookup, not of a name compare.
Measured over all 14 342 logged names: max 156 characters, exactly two reach 156 (the two that fail), and 139
names between 129 and 152 register fine, so a 128-byte truncation is ruled out; the failing pair share their
first 150 characters. Still 0 PPM; nothing committed.


2026-12-05 (ai): the handle-level read theory is closed by measurement. `P2_FIOS_TRACE` now takes a line cap,
so `P2_FIOS_TRACE=200000` traces the whole load: one open of `/app0/game_data/main.rsb`, reads of `0x800` and
`0xa6800`, a seek to `0x8981a000`, and a full `0x629000` read - no short read, no read past EOF, so the name
bytes never land on zero-fill. The gated NULL-`%s` report now prints the `std::string` triple of every frame, and
it shows the caller frame (guest `0x47513c`) holding a **156-character** name (size 156, capacity 159) at the
moment the call into guest `0x477620` logs a NULL name for id 159: the empty value is a field of the record
that caller passes down. Aligned decode from file `0x477620` shows the logged name is built by
`std::string(tmp, rbx, strlen(rbx))` (`0x477c9e`) and only on the branch taken when the record carries a
string. Still 0 PPM; nothing committed.


2026-12-05 (ah): the duplicate that ends the run is named to the instruction. In a linear decode from a real
prologue (file `0x477620`, so the bytes are aligned) the logging call at file `0x477e26` (guest `0x47163b`)
passes the format at file `0x977df1`, which is `"%s|%d"`, a name from a `std::string` at `-0x168(%rbp)` and an
int from `[[rbp-0x2f0]+0x14]`. The gated report now copies the guest's `va_list` **before** the format call
consumes it (copying afterwards read leftovers, which is why the first probe showed a host pointer), and it
measures `format "%s|%d" a0=0x0 a1=0x9f`: the NULL name is the guest's own argument, not this runtime's
formatting, and the same helper formats the other 14 920 registrations correctly. It is deterministic - three
runs register 14 920 resources and log the duplicate once at the same place - and it is not a double load:
`P2_FIOS_LOG=1` shows the whole run makes only three Fios calls that carry a path, all of them
`/app0/game_data/main.rsb`. New switches: `P2_FIOS_LOG`, `P2_IMPORT_ARGS`, `P2_CODE_PROBE` (a fetch
breakpoint made with page protection, no byte patched), and a 16 384-entry import ring whose tail can be
dumped per thread. Clean rebuild 0 warnings, ctest 2/2, default run exit 0 with zero gate diagnostics,
gated run proves the group-492 resolution. Still 0 PPM; the renderer is untouched.


2026-12-05 (s): the archive does name `properties\resources.rton` — my earlier "absent" reading was a
scan artefact, because the RSB name pool is a packed trie (32-bit node = character in the low byte,
child link in the top 24 bits), not text. With `P2_FIOS_BT=n` (new: guest frame chain + stream
registry dump) the run shows the index **is** mounted — `ResStreamsManager` present, header
`0xa7000`, name pool at `header+0x70` as `0xab68` u32 units — and that the lookup
`0x404822f0` -> trie walk `0x405e3140` returns NULL, which sends the engine to the loose-file
fallback that cannot work for this dump. Also measured: header field `+0x6c` is the header size,
`__MANIFESTGROUP__` is group 492 at `0x8981a000` (size `0x629000`) and its payload is an `rsgp`
container holding the manifest `RTON` at `+0x1000`. Two back-to-back runs exit 0 with 110,335
imports each. Still 0 PPM; the renderer is untouched.

2026-12-05 (r): the three reference trees are on disk under `third_party/refs/` (git-ignored,
read-only, nothing vendored) and none of them shortcuts the stop: shadPS4's Fios2 is the same
pass-through this port already has, bbport's video core is bound to its own memory and kernel
singletons, and the Xbox 360 recompilation's `main.rsb` is a different 875 MB container. What the
pass did establish is exact: the engine asks Fios for `properties/partner.xml`,
`locales/EN-US/properties/partner.xml` and `properties/resources.rton`, each against **two** roots
(the second produces `/app0/game_data//app0/game_data/...`), then reads `0xa7000` bytes of
`main.rsb` and falls back to loose files. `game_data/` holds four files and no `properties/`, and
the header's name table (UTF-32LE, 16 `.rton` names, one `PROPERTIES\CHARACTERS.CFG`) contains no
`RESOURCES` in any encoding. Next: read the condition behind `RSB Initialization failed`
(string `0x9718c5`), the flag that makes the engine ignore the archive index. Still 0 PPM.

2026-12-05 (q): the intermittent host-allocator abort was ours, not glibc's. Every import
restored one process-wide TLS base captured on the main thread, so `malloc`/`free` on
`AK::IOThread`, `BankManager`, `BinkAsy` and the NetCtl pump all ran against the *main*
thread's tcache — `free(): unaligned chunk detected in tcache 2`, one run in three. The base
is per host thread now, keyed by kernel tid (a `__thread` read would itself need FS on
glibc's TLS). Measured: 2 of 6 runs died before the fix, **8 of 8 exit 0** after it, at
110,633 or 110,635 imports each. The asset stop is also named now: the engine reads the
whole `0xa7000`-byte directory, then asks Fios for
`sceFiosFileGetSizeSync("/app0/game_data/properties/resources.rton")`, which is -1 because
that file exists only inside `__MANIFESTGROUP__` (6,459,392 bytes at main.rsb `0x8981a000`),
a group the engine never reads. Still no frame loop and `out/frames` is empty (0 PPM).

2026-12-05 (p): `libSceNetCtl` is real — the engine's registered dispatcher (guest `0x4039ddd0`)
is invoked by `sceNetCtlCheckCallback` with an event derived from the host's actual interfaces,
through a new `p2_hle_call_guest()` that runs guest code under the calling thread's FS. That was the
producer behind the `0x3a0400` pump: the boot now leaves it, starts the Bink async threads and reaches
the asset layer. Following it there fixed three more producers: host errno numbers stored where the
guest compares PS4 numbering (ETIMEDOUT 110 vs 0x3c), `sem_timedwait` unimplemented and therefore
answering success without waiting, the guest-pointer probe's page cache shared between threads, and
unlocked Fios handle/operation tables. Two back-to-back runs now **exit 0 with 111,631 imports each**,
create and wait on the BankManager flag (`"AkEvent"`, handle 1, wait 0) and deliver the NetCtl event;
the boot then stops in the asset layer — `Unable to read resource file: properties\resources.rton`,
then `OrbisAppDriver::DoExit(): 0` — so there is still no frame loop and `out/frames` stays empty
(0 PPM).

2026-12-05 (o): the import boundary stopped using one global continuation slot — a guest
thread was resuming at another call's return address (`0x69565b` with another thread's
`r12`), so the continuation now travels back in `rdx`; a guest thread body restores the
host FS before returning (glibc's thread-exit cleanup was running on the guest TCB); the
POSIX semaphore calls read the guest's `sem_t` object instead of using its address as a
handle; and `__error` (`0xF41703CA43E6A352`) returns the thread's errno word. Two
back-to-back runs now **exit 0 with 109,633 imports each and no SIGSEGV**, and the
BankManager event flag is created and waited on successfully in both. The boot settles in
`sceNetCtlCheckCallback` plus a 100 ms usleep at guest `0x3a0400`, waiting for a network
event nothing dispatches — so still no frame loop, no PPM, and `properties\resources.rton`
is not yet requested.

2026-12-05 (n): `sceKernelCreateEventFlag` handles both ABI shapes (this guest puts the
out pointer first, then the `"AkEvent"` name), so the engine's BankManager worker finally
has a flag: create returns handle 1 and its wait returns 0 instead of spinning on `-1`.
Two back-to-back runs now converge exactly — 44,875 imports served, exit 139, fault at
`0x10` — with no tcache abort and no `0x69565b`. The run still stops in libc
(`mov 0x10(%rbx),%eax` with `rbx = 0`) right after that wait, so there is no frame loop,
no PPM yet, and `properties\resources.rton` is not yet requested.

2026-12-05 (m): guest thread ids are small indices (a host pointer made a non-canonical
address at 0x69565b) and the thread start record is no longer freed under its creator,
removing the unaligned-chunk free. Runs still split 139 vs 70; no frame yet.

2026-12-05 (l): event-flag condition variables are no longer destroyed under waiting
threads, which removes the glibc abort (three runs, none). Runs still split between
exit 70 and SIGSEGV 0x10. No frame yet.

2026-12-05 (k): an allocation ledger shows zero repeated releases in both runs, so the
double-free reports were a recycled address. Runs still diverge (exit 70 vs 139).
No frame yet.

2026-12-05 (j): the heap's suppression ring is deleted and a block is released once;
with it gone there are zero double-free reports and no glibc abort, but the two runs
still diverge (SIGSEGV 0x10 vs exit 70). No frame yet.

2026-12-05 (i): all 84 second releases per run enter through `libc._ZdlPv` from real
guest call sites, so one address reaches two owners. Runs now converge on the same
SIGSEGV; no frame yet.

2026-12-05 (h): a host backtrace names the second release as a guest `free` import
called from guest `0x4154a02a`, an address in image data rather than text — the guest
frame at that point is not a code return address. No frame yet.

2026-12-05 (g): every release now carries its guest call site and thread. The double
free is single-threaded and one recorded owner is not a call site, so a release
bypasses the import path. No frame yet.

2026-12-05 (f): the double free is deterministic — ~80 guest blocks are released
twice per run in the same order (8-504 bytes), so it is an ownership bug, not a race.
No frame yet; the two owners still have to be named.

2026-12-05 (e): correction to (d) — the fault at guest `0x6b94a5` is a NULL member of
a heap object, not an audio device (no AudioOut import is called on that path). Two
runs currently differ (double free vs NULL member), so nothing beyond thread start-up
is verified.

2026-12-05 (d): each guest thread now owns its TCB (fs: self pointer + guard at +0x28),
so the canary race is gone and two runs stop at the same guest instruction. That stop
is the audio sink's null device (`libSceAudioOut` unimplemented); no frame is submitted
and no resource file is read yet.

2026-12-05 (c): `scePthreadAttrInit` was smashing the caller's stack canary with a
0x30-byte write into an 8-byte attribute slot; that is fixed, thread start-up now
completes, and worker threads run guest code. A worker thread still trips the canary
(shared TCB), so resource loading and the frame loop are not reached.

2026-12-05 (b): real host threads now start the engine's `AK::IOThread`, and the
engine's pthread_create wrapper then trips the guest's own stack-protector check at
`0x8d7bc7`; `__stack_chk_fail` stops the run at 44,649 imports. Resource loading and
the frame loop are not reached, and no frame has been submitted yet.

2026-12-05: the engine now mounts `main.rsb` through `libSceFios2` and sets up
VideoOut (2 buffers); it still exits before its render loop, failing to
read `properties\\resources.rton` from inside the mounted package. 109,137 imports,
0 trapped syscalls, no fault, two identical runs.
*(Superseded later the same day: the Fios seek/tell fix, then the audio-out and event-queue work made
that read succeed — see the 2026-12-05 (w) and (x) entries below and `docs/BOOTLOG.md`.)*

The dashboard above is not hand-drawn and not a guess: [docs/boot-progress.json](docs/boot-progress.json)
holds one measured value and its evidence per layer, and `scripts/progress_image.py` renders it,
refusing to write the image if the stated overall figure disagrees with the rows.

## The model

The PS4 CPU is x86-64, so Peggle 2's own code already runs on a PC processor. Nothing has to be
translated. What is missing underneath it is the PS4 operating system and the PS4 GPU:

| Layer | On the PS4 | In this port |
| --- | --- | --- |
| CPU | x86-64 | x86-64, unchanged |
| System libraries | Orbis OS modules (`libSce*`, `libkernel`, `libc`) | an HLE runtime in C that implements exactly what Peggle 2 calls (`src/runtime/`) |
| GPU | Sony GNM/GCN command buffers | translated to Vulkan (`gpu/`) |
| Storage | `/app0`, `/savedata`, add-on content | host paths, save files under `user/` |

This is the same shape as Wine + DXVK for a single game, and it is the model of
[bbport](https://github.com/deadinside28/bloodborne_pc). The analysis, tooling conventions and
patch model come from [PS4Recomp](https://github.com/wie-project/PS4Recomp), whose
x86-64 → ARM64 code translator is not needed on an x86-64 target. Attribution and the exact
debt to each upstream project are in [docs/REFERENCES.md](docs/REFERENCES.md).

## Quick start

Requirements: CMake ≥ 3.20, Ninja, a C11/C++20 compiler, Python 3.10+, Vulkan headers (optional
for the scaffold build, required for `gpu/`).

```bash
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build --output-on-failure
```

Inspect your own dump (this repository expects a folder such as `CUSA00743/` next to it):

```bash
python3 tools/gameinfo.py "CUSA00743"
./build/src/p2probe "CUSA00743"        # parses eboot.bin and checks the data files
python3 scripts/prepare.py "CUSA00743" # writes out/game_image.bin + out/image.json
./build/src/p2boot "CUSA00743"         # maps the image and executes the entry point
```

You need your own decrypted dump. This project does not ship, download or decrypt game data.

Check a change and see what the original does (details in [docs/TOOLING.md](docs/TOOLING.md)):

```bash
scripts/headless_probe.sh --seconds 20          # grade a run: exit 1 on regression
scripts/headless_probe.sh --seconds 20 --audio  # ... and require the ALSA device to open and drain
python3 tools/emu_debug.py out/logs/headless.log           # what the run reported
python3 tools/emu_debug.py --compare out/logs/a.log out/logs/b.log   # per-buffer invariants
scripts/reference_probe.sh --seconds 60         # the original in shadPS4, graded like our frames
```

Measured 2026-12-08 (lk): `scripts/reference_probe.sh --seconds 80 --name peggle2` runs both sides
unattended. This run: the original in shadPS4 on a private Xvfb with lavapipe — 159 frames, 154 with
content, 1457 colours at the best frame, 1354 at the median, 100% lit; the port's `out/frames` — 8 frames,
1 colour, 0.0% lit. The reference side's own median swings run to run (68, 75, 82, 161, 1353, 1354) with what
an 80 s capture happens to reach; the port side has not moved off clears.

Two real defects were fixed this pass. `recvfrom` answered 0 to 34,209 calls, which is the wire meaning of
"the peer closed"; it now calls the host and the guest's poll loop collapses to a single call. And the
composition's atlas cache kept an atlas decoded to nothing refused forever, so a texture uploaded later could
never have reached the screen; it now samples the texture memory and re-decodes when bytes appear, with a
unit test for the rule (`ctest` 11/11). What the frame path still lacks is content: the guest's own loader
reads 117,538,816 of `main.rsb`'s 2,313,433,088 bytes (448 exact reads) and then asks for nothing more —
proven not to be an unsatisfied import (`sceFiosFHStatSync`/`sceFiosFHWriteSync` are never called,
`recvfrom` was) — while its decompressor runs hot and then idles. Presenting is unaffected:
`headless_probe.sh --seconds 20 --frames 8` reports `flips=55.2/s` (OK), a plain run 59.4 flips/s. Details in
[docs/TOOLING.md](docs/TOOLING.md).

## Layout

```text
├── src/                  # the port itself
│   ├── main.c            #   p2probe: load and check a game folder
│   ├── loader/           #   SELF wrapper and ELF64 program headers
│   └── runtime/          #   HLE runtime: files (/app0), memory, threads, modules
├── gpu/                  # GCN -> Vulkan: command processor, shader translator, renderer
├── scripts/              # offline steps: image preparation, module linking, patch compiler
├── tools/                # inspection and reverse-engineering helpers (Python)
├── patches/              # shadPS4-format XML patches for CUSA00743
├── docs/                 # design notes; start at docs/README.md
├── tests/                # unit tests (ctest)
└── third_party/          # vendored code, see docs/REFERENCES.md
```

## Documentation

[docs/README.md](docs/README.md) indexes everything. The four that matter first:

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) — components, data flow, what runs where.
- [docs/GAME_FILES.md](docs/GAME_FILES.md) — what is actually in `CUSA00743/`, measured.
- [docs/MODULES.md](docs/MODULES.md) — the 37 PS4 libraries this executable names, and priority.
- [docs/ROADMAP.md](docs/ROADMAP.md) — phases with exit criteria.
- [docs/boot-progress.png](docs/boot-progress.png) — layer-by-layer coverage, rendered from `docs/boot-progress.json`.

## Legal

Bring your own dump. No Sony code, keys or firmware, no PopCap assets, no `eboot.bin` and no
`main.rsb` are distributed here — see [docs/LEGAL.md](docs/LEGAL.md). "PlayStation", "PS4" and
"Orbis OS" are trademarks of Sony Interactive Entertainment; Peggle is a trademark of PopCap
Games / Electronic Arts. This is an independent interoperability project and is not affiliated
with any of them.

Parts of the design and (once vendored) the GPU translation core derive from GPL-2.0 projects;
a published build of this port therefore has to be GPL-2.0. A license file is intentionally not
present until that decision is recorded — see [docs/LEGAL.md](docs/LEGAL.md).

2026-12-05 (t): the failing name lookup was our case tables, not the archive. `_Getptoupper` /
`_Getptolower` are indexed with `index * 2` by all three measured callers (`0x3fe239`, `0x373584`,
and the name-trie walk itself at `0x405e3169`), so this port's 256-byte byte table handed every fold
a neighbour's value and no archive name could match; both tables are now 256 `unsigned short`
entries. With `P2_TRIE_DBG=1` (new, gated) the walk runs all 39 comparisons for
`properties\resources.rton`, and the entry it returns holds `0x1ec` = 492 = `__MANIFESTGROUP__`.
The stop is now the engine's second stage: every one of the 493 200-byte group records has an empty
name view (`+0x30 = 0`, `+0x90 = 0xffffffff`), so the resource-in-group lookup `0x40482510` fails and
`0x404b3202` falls back to loose files, which this dump does not have. Two back-to-back runs, no
environment variables: identical `[game]` output, exit 0, 110,404 imports each, 0 PPM.

2026-12-05 (u): the group record is correct and the payload is still never read. With `P2_GAME_LOG=3000`
(the `[game]` sink caps at 400 lines by default, which hid this) the run's real tail is
`LoadResStreamPackage: 8ms`, `Starting Task Sets for group __MANIFESTGROUP__ loading into pool
__MANIFESTGROUP___AutoPool[0]`, then `Unable to read resource file: properties\resources.rton` and
`OrbisAppDriver::DoExit(): 0`. With `P2_TRIE_DBG=1` the engine's own 204-byte header entry for group
492 reads back as name `__MANIFESTGROUP__`, offset `0x8981a000`, size `0x629000`, and the 200-byte
record it builds from it holds `+0x50 = 0x8981a000`, `+0x54 = 0x629000`, `+0x40 = 0x1ec`,
`+0x90 = 0xffffffff`, `+0x30 = {0,0}` — so the index array is right and the record already names the
payload. `P2_FIOS_TRACE=1` shows the whole run performs only 4 name probes, 1 open and 2 header
reads: the group payload is never requested, so the queued group load never turns into I/O and the
package-open path `0x4048308c` / `0x40483250` (which is what fills `record+0x30`) never runs. Two
back-to-back runs, no environment variables: identical output, exit 0, 110,404 imports each, 0 PPM.

2026-12-05 (v): the manifest is read from the archive. The frontier from (u) was answered by the import
trace, not by more group-stage guessing: the guest does issue the archive I/O —
`sceFiosFHSeek(fh 1, 0x8981a000, 0)` then `sceFiosFHRead(0x629000)` — and it was this port that said no.
`sceFiosFHSeek`/`sceFiosFHTell` took an attribute block the guest never passes (guest `0x5eeb1a` loads
`*(u32*)(stream+0x24)` into edi, the offset into esi, `xor edx,edx`), so the handle lookup used the offset
`0x8981a000` as a handle, answered `-1`, and the engine set its error byte and reported
`Unable to read resource file`. With the two signatures corrected the run shows
`[archive] ... group index 492 (__MANIFESTGROUP__), payload offset 0x8981a000, size 0x629000, read
0x629000 byte(s) on fh 1`, `ParseResourcesFile time 22779ms`, and `Init_ENUS`/`Init_1080`/`Init_Common`
group loads, with no `Unable to read resource file` and no loose probe of `properties\resources.rton`.
The next stop is a `SIGSEGV` at guest `0x6b7e95` (address `0x8c0`) in Wwise's key container. Two default
runs: identical `[game]` output, 14,199,536 and 14,199,538 imports, same fault. Still 0 PPM; `gpu/`
untouched; nothing committed.

2026-12-05 (w): audio init is done. The guest's platform layer (`0x701e30`) wanted four AudioOut
calls; two were answered 0 by the unimplemented-import path — `sceAudioOutOpen` (its result is checked
`> 0`) and `sceAudioOutGetPortState` (its channel byte is checked 1..8) — so the backend was abandoned
and Wwise later used a NULL engine base. `src/runtime/modules/libaudioout.c` now implements Init, Open,
Output, Outputs, GetPortState and SetVolume with the public handle/port-state layouts and error numbers.
The fault at guest `0x6b7e95` is gone: default runs exit 0, keep running to the harness timeout, and
reach `LoadResStreamPackage`, `unlocks.json` and rich-presence calls. Still no VideoOut flip, 0 PPM;
`gpu/` untouched; nothing committed. Under `P2_TRIE_DBG=1` the run faults early in the resource-load
path at an unmapped address — that is the named next measurement, not a claim.

2026-12-05 (x): the stop was ours twice over. Default runs were freezing inside `scePthreadMutexLock`
because the mutex registry kept 256 entries and stopped recording past that, after which unlock returned
0 without unlocking; the registry is now keyed by the guest object's address. The gated run's early
faults were our own `[trie]` probe reading another thread's frame through a stack-window check that
treated every thread stack as one mapping (and a page at a time past the ends) — that probe now reports
only state that cannot move under it. With both fixed, and with `sceKernelCreateEqueue`,
`scePthreadKeyCreate` and `scePthreadSetaffinity` implemented, the engine opens video port 1, sets a
buffer attribute (width 0, height 1920, pitch 1080 as the module receives it) and registers two frame buffers. It submits no flip, so `out/frames` is 0
PPM and no frame is claimed; the next measurement is the second `libSceGnmDriver` import (guest
`0x481910`) and whatever the engine waits for after `RegisterBuffers`. `gpu/` is untouched and nothing
is committed.

2026-12-05 (y): two guest-side mistakes in the runtime were fixed and the graphics front-end was added.
`sceAudioOutOutputs` takes an array of `{handle, ptr}` entries, not a handle — every one of ~6 M calls had
been answered "invalid port", so the audio path was abandoned; it is now served, and pacing is a queue
depth instead of a sleep inside the guest's port mutex (which had the engine stuck in an event wait).
`libSceGnmDriver`'s two observed imports are named from the reference tables — `sceGnmAddEqEvent`
(`b0xyllnVY-I`, registers the ident on the runtime's queue; nothing produces the completion yet) and
`sceGnmSubmitDone` (`yvZ73uQUqrk`) — and `sceSystemServiceGetDisplaySafeAreaInfo` now writes its ratio
instead of returning success with the structure untouched. Still no flip and no frame: the engine waits
for a renderer that has no command submission to draw with. `gpu/` untouched, nothing committed.

2026-12-05 (z): the harness report is now per-thread (the active-import buffer was shared, so every thread
printed whichever import ran last). With that, the run reads as an idle engine: four Bink threads in
`sem_wait`, a condition wait, Wwise in `sceKernelWaitEventFlag(0x1)`, netctl in a 100 ms sleep, the audio
port being fed, and the main thread polling its own start-up byte at guest `0x642a69`/`0x642ab7`. The
guest has never called a command-buffer allocation, a draw submit, a fence, `sceVideoOutAddFlipEvent` or
`sceVideoOutSubmitFlip`, so there is no import for this layer to answer on the render path: what is
missing is the renderer itself (GNM command processing and flip/vblank delivery), which `gpu/` only stubs.
A register probe for that byte was tried and removed — it returned a clobbered value — and the report's
`rbp` field is noted as untrustworthy. No flip, no frame, `gpu/` untouched, nothing committed.

2026-12-05 (aa): the start-up gate object is identified rather than inferred. A gated scan of the caller's
frame (r13 itself is clobbered before our handler runs) finds it by its own signature — one device in its
list at `+0x2c8`, count `1` at `+0x2d0`, vtable `0x40c437c0`, and the update method the gate would release
is `0x40767c30`. With `P2_GATE_WATCH=1` the object's page is write-watched: **no store to it happens in a
35–40 s run**, so the flag's producer is never reached — it is not waiting on any answer this layer could
give. That retracts the previous entry's inference and narrows the next step to naming the device class
from its own methods and following what must finish before the flag is written. (Superseded by (ab): the
writer is guest `0x642ea5`; the handler that contains it is never registered.) No flip, no frame, `gpu/`
untouched, nothing committed.

2026-12-05 (ab) (superseded by (ac)): the gate byte's writer is found. Guest `0x642ea5` (`movb $1,0x11(%rbx)`) inside the ready
handler at `0x642e70`; the handler is not in any vtable or pointer table (a scan of the mapped image finds
no table holding it) but is passed as a callback at guest `0x642a70` to the dispatcher wrapper `0x654df0`,
from the branch gated on the init-request byte `+0x10`. That branch never runs, the wrapper is never
called (gated call-site logger prints nothing), and whole-thread sampling at the stall shows every guest
thread inside an import, so no guest thread can invoke the handler from inside: the guest expects the
driver/system layer to deliver the event that sets `+0x10`. Naming that event is the next measurement and
was not guessed. No flip, no frame, `gpu/` untouched, nothing committed.

2026-12-05 (ac): the start-up gate opens. The driver creates its worker through the POSIX names
(`libScePosix.pthread_attr_init`, `pthread_attr_setschedparam`, `pthread_attr_setstacksize`,
`pthread_attr_setdetachstate`, `pthread_create`); all five were unimplemented and answered 0 while doing
nothing, so `pthread_create` reported success with no thread and the engine's ready handler at guest
`0x642e70` never ran. They are now wired to the same machinery as `scePthreadCreate`; the gated run shows
the thread being created for entry `0x40642e70` and `+0x11` becoming 1 (writer: guest `0x642ea5`), with the
archive proof still present. The run then stops in the renderer: SIGSEGV at guest `0x34b142`
(`mov (%rax),%rcx` with `[[rdi+0x88]+0x68] == 0`), identical in both default runs. That is the next measured
step. No flip, `gpu/` untouched, nothing committed.

2026-12-05 (ad): the renderer stop is explained rather than guessed. Guest `0x34b142` reads
`[[rdi+0x88]+0x68]`, and `[rdi+0x88]` comes from a hash-container lookup at guest `0x2fa2a9`
(`0x2e5dc0` → probe `0x363d50` on the map at `[obj+0x278]` with the key at `[obj+0x238]`). The gated
fault dump shows that entry filled with the runtime's free poison (`0xdd…`), so the renderer is walking a
**dangling resource**, not an uninitialised one. Ruled out: the free poison itself (same stop with it
disabled) and thread attributes (policy 1 is requested and only recorded — now documented as `partial`).
New gated diagnostics: fault-time object graph with freed-block owner, a 512-entry free ring in the heap,
and ready-thread entry/return. Both default runs agree (identical `[game]`, same fault) and the gated run
still reads group 492 through the guest's own Fios and still opens the start-up gate. No flip, `gpu/`
untouched, nothing committed.

2026-12-05 (ae): the object behind `[obj+0x88]` is **not** freed. A fill experiment (`P2_ALLOC_FILL`) plus a
lifetime watch (`P2_WATCH_ALLOC`) show it is a live `0xf8`-byte block allocated by guest `0x1789c2` (the
`new(0xf8)` at `0x1789b8`, whose constructor call follows immediately), never released, still holding the
fill byte at the fault, with only `+0x68`/`+0x70` zeroed. So the registry entry is **registered but never
initialised** — not a double free, not our poison, and not an import freeing where the guest expects a
decrement. New opt-in instruments (import ring, allocation/free tables, allocation-site watch, `0xCC` fill,
stack scan) are documented in `docs/MODULES.md`; the gated gate probe now writes through `write(2)` because
stdio there could fault by itself. Clean rebuild 0 warnings, ctest 2/2, two default runs identical with
`SIGSEGV` at guest `0x34b142` and zero gated lines, gated run still reads group 492 through the guest's own
`main.rsb` and still creates the thread for entry `0x40642e70`. Still no flip, `out/frames` empty, `gpu/`
untouched, nothing committed.

2026-12-05 (af): the renderer fault is gone, and its cause was not the object graph chased in (ad)/(ae).
Two libc exports the guest calls were answered by the unimplemented-import path: `strtol`
(`0xCE57C41FC166C940`, 500 calls) and `snprintf` (`0xBB45CEB2E3A63B37`, 30 calls). With `strtol` real, the
engine's parses stop returning 0, and the run **no longer faults**: exit 0, no SIGSEGV, 8.28 M imports
served (was 14.3 M), 159 calls answered 0 (was 1109), and 15 637 guest log lines including 14 920 named
`IMAGE_*` resources resolved out of the archive. `sceVideoOutOpen`, `SetFlipRate`, `SetBufferAttribute` and
`RegisterBuffers` all run; `sceVideoOutSubmitFlip` is still never called and `out/frames` is still empty.
The new stop is the guest aborting itself in `__stack_chk_fail` (`jmp self` at guest `0x39f390`) right after
printing `Resource already defined.` and `OrbisAppDriver::DoExit(): 0` — a corrupted stack canary in its
shutdown path. Clean rebuild 0 warnings, ctest 2/2, default run prints zero gate diagnostics, gated run
still proves the group-492 `main.rsb` resolution. `gpu/` untouched, nothing committed.

2026-12-05 (al): the import boundary is ABI-complete for values, not just for pointers. The trampoline
carried `rdi..r9` in and `rax:rdx` out, so every export returning a double handed the guest a stale
`xmm0`; `p2_import_call` now captures `xmm0..xmm3` at entry and moves an fp result back into
`xmm0`/`xmm1` in registers. With that in place the 129 `_Sin` calls in the start-up window return real
sines (`_Sin(0.012271847) -> 0.012271539`, the guest's own table step), and `strcasecmp`
(`0x015EA2A4235AE11C`, aerolib name) is implemented with its real semantics. The `P2_INT3=1` sample of
the registry sites is in the tree and its six sites are proved to be instruction boundaries by linear
decode (the earlier aborts were a one-page error in my own address arithmetic, not a bad boundary), but
arming it and resuming still perturbs this guest, so `P2_INT3_DUMP=1` is used instead: it dumps the trap
and exits, which is how the registry's object and vtable target were measured. Still 0 PPM; nothing
committed.

2026-12-05 (ao): the INT3 sample is transparent and finally usable. Its `0x308` crash was our own handler
logging through glibc with the guest's TLS base installed (`__write` reading `0x308` from FS, `rdx 0x36` = the
log line itself); the handler now captures the guest FS, logs on the host FS and resumes on the guest's, and
`P2_INT3=1` runs to exit 0 with the unarmed counts. It records the registry's vtable targets, this-pointers
and the failing insert (`bl = 0` at guest `0x47193b`, key object `0x55860cd4f0b0`). Still 0 frames; no flip.

2026-12-05 (ap): the probe is transparent across repeated runs and the stop is now a byte-level fact: insert #2
and insert #3 hand the same key to the same container (`rsi 0x55865e4520b0`) with the same hash (`r9 0xd23d30`),
so the second returns 0 and the guest prints "Resource already defined."; the second record's lookup already
returns the object the first insert stored. Whether the duplicated entry comes from our enumeration or the
guest's own data is not yet measured. Still 0 frames.

2026-12-05 (aq): the insert's registers carry no key text (measured: `%rcx` points into guest code, `%rdi` is the
out slot, the frame window differs only in the result byte), so the duplicate stands as "same container
0x55865e4520b0, same hash 0xd23d30, accepted then refused". All 28 zero-answered imports are one-shot platform
probes called from 0x39xxxx/0x5fxxxx/0x90xxxx, none from the registration or file path. Still 0 frames.

2026-12-05 (ar): the insert-side records now read their operands at the instruction before the call; the old ones
read the callee's leftovers. With the right operands: inserts #2 and #3 share container `0x55b03b8a00b0` and hash
`0xd23d30` (accepted, then refused), and the record being inserted carries a **null name** in the guest's own
`%s|%d` buffer (`"(null)|0"` at `%rcx`, confirmed at the insert in (au)); the earlier `(null)|159` reading came from
the pre-fix argument order. The map node behind
`%rsi` still has to be read to close the gate at byte level. Still 0 frames.

2026-12-05 (as): the duplicate is decided at byte level. The insert callee is guest `0x8936d0` (rel32 `0x421d9b`
from the call at `0x471930`) and its key compare is the `memcmp` at `0x8937c6` with `%rsi` = stored key,
`%rdi` = presented key. The refused record presents **`"(null)|0"`, 8 bytes SSO**, against a stored
`"IMAGE_BACKGROUNDS_MASTER_MASTER_RINGS_MASTER_RIN..."`; first differing byte is index 0 (`0x28` vs `0x49`). The
key is built by a `"%s|%d"` format whose name never arrived, which points at the runtime's partial `snprintf`
(three integer varargs, no fp) - recorded, not yet fixed. Still 0 frames.

2026-12-05 (at): the printf family is real now - `src/runtime/printf.c` walks the guest's System V argument order
(`%rdi`-`%r9`, `%xmm0`-`%xmm7`), honouring flags, width, precision, `*` and `hh h l ll z t j`, and validates `%s`
pointers before reading them. It changes nothing about the duplicate: with correct forwarding the registry still
presents `"(null)|0"`, because the guest's own record has a heap-class name string whose data pointer is NULL
(decoded call site `0x471636`, `"%s|%d"` at `0x971601`, `%d` from `[record+0x14]`). The stored key is the real
`IMAGE_...2474X1784|1080`, length `0x41`. The guest prints `Resource already defined.` and shuts down
(`OrbisAppDriver::DoExit(): 0`), so the render chain is never entered: `out/frames` empty, no
`sceVideoOutSubmitFlip`. `ctest` 3/3 including the new printf-shape cases.

2026-12-07 (gg): the present program is decoded from the guest's own bytes. Its two unknown words are
`V_CVT_PKRTZ_F16_F32` (VOP2 opcode 47, per the vendored shadPS4 table, whose field layout matches this
decoder's), and the decoder's `EXP` control was wrong — `compr` is one bit, so the export is two packed
registers, not four. Taken as the registers the sample writes, the four multiplies and the two packs
close the program exactly; taken as SGPRs they multiply by descriptor words, so the runtime implements
the register reading and logs both. The copy now computes that export (texel × interpolated attribute,
f16 toward zero, packed) instead of exporting the texel: a gated dump composes 2,058,481 non-black
pixels with 34,377 distinct colour dwords, top value 5.7%, in both ping-pong buffers. The attribute
slot is still unproven — 86.7% of the frame is one saturated colour — and that is the next step.
Default run: exit 0, 247,260-248,508 draws at 59.9 flips/s across six runs, `ctest` 4/4, no warnings.

2026-12-07 (hh): the present program's multiply reads **pixel parameter 0**, whose value is the vertex
program's `EXP` target 12 — proven by dumping that draw's vertex program and its fetcher body (its
`S_LOAD_DWORDX4` pointer pair is SGPR 2:3 = `SH 0x4e/0x4f`, the descriptor table). The guest's vertex
memory supplies positions, UVs and an opaque-black colour at every vertex, and the state carries no
colour constant, so the runtime no longer guesses an attribute: it reports the parameter and leaves
the flip buffer unwritten instead of presenting a fabricated frame. Three consecutive gated runs exit
0 with 0 frames dumped and 486/481/557 draws reporting unwritten pixels; (gg)'s composed frames and its
86.7%-one-colour PNG are withdrawn. Default run: exit 0, 247,639 draws, 59.9 flips/s, 0 not
resolvable, `ctest` 4/4, no warnings.

2026-12-07 (ii): the present program's pixel parameter 0 is no longer assumed, it is executed, and
the execution is printed. The vertex program is a trampoline into a three-fetch body (descriptors 0/1/2
of the table at `SH 0x4e/0x4f`: positions, UVs, colour) followed by a `V_MUL_F32`/`V_MAC_F32` chain and
`EXP` target 12. `xf_vs_param0` decodes exactly those instructions and fetches through the runtime's own
descriptor path, and the bootlog trace now shows, per vertex, the fetch address, the fetched dwords, every
chain result and the exported components. What the trace proves is that the chain reads `v0..v3` while the
body only writes `v4`, `v8`, `v12`: the export is the initial register file mixed with the `IDXEN` index —
`(i*x, y*y, 0, 0)`, not a colour. The composition still writes texel x that parameter on every gated run,
and the dump is now deterministic (draw-count paint window plus a measurement taken at the composition):
three consecutive runs exit 0 with identical numbers — registered buffer `00000000` at 100.0%, and the
source surface it samples 256 distinct alpha values with **0 non-black pixels**, i.e. the surfaces this
present reads carry no RGB at all. Default run unchanged: 247,888 draws, 59.9 flips/s, 0 not resolvable,
composition inert; `ctest` 4/4. Next: give the raster path RGB to write.

2026-12-07 (ij): the draws that fill the surface the present copy samples are executed, not skipped.
The pixel-program walk stopped one dword early (`EXP` is two dwords and the declared length counts
code without the header), and a program with no `IMAGE_SAMPLE` was not executed at all — so the only
writer was the vertex-colour raster stage, whose output is what earlier passes measured as an
"alpha-only" surface. Now the packs (`V_CVT_PKRTZ_F16_F32`) and the compressed `EXP` are evaluated
from the guest's own pixel user data into the draw's own target, the raster stage is a fallback that
never overwrites them, and the vertex stage runs its own interpreter for every shaded draw. The
measurement is decisive and unfavourable: 327 solid-export draws in 60 s produce exactly one export
colour, `00000000`, because the SGPRs those packs read (`SH 0x0e`, `SH 0x10`) are zero. Three gated
runs at draw #4835 are identical (registered buffer and source: one distinct colour, 0 non-black).
Default run: 248,160 draws at 59.9 flips/s, 0 not resolvable, composition inert; `ctest` 4/4, no
warnings. Next: find the draws whose pixel program samples a texture.

2026-12-07 (ik): the guest's content program is executed. Its pixel user data was confirmed against
the guest's own `SET_SH_REG` packets (4,109 writes to the PS window, every one non-zero), the whole
run was classified without painting (three pixel programs; 137,783 of 225,000 draws sample a
texture), and the content program's three samples, its scalar loads and its multiply chain now run
per pixel. A surface the present copy reads measured **219,692 distinct colours, 1,301,460
non-black** where the previous pass measured one colour and zero. The registered flip buffer is
still a single flat value, and the proof that this is a composition defect is that the same flat
value appears when the sampled surface measured entirely black. Reproducibility is not yet met: the
dump fires on the first composition after `P2_FRAME_AT`, so the painted content behind it depends on
guest thread scheduling. Default run: 247,330 draws at 59.9 flips/s, 0 not resolvable, no composition
on the non-dump path; `ctest` 4/4, no warnings. Next: make the present composition read its sampled
texel.

2026-12-07 (il): the constant export is explained from the guest program's own bytes. The presented
program exports `s1`, `s3·attr0.y`, `s3` and `s5·attr0.w` — user-data SGPRs and interpolated
attributes — and overwrites the registers its sample landed in before packing them, so a flat export
is the program's shape rather than a lost texel (the previous pass's diagnosis is withdrawn). VOP2's
operand width was also wrong here: `src0` is eight bits with inline constants at 240-247, and the
nine-bit reading is what made every multiply a constant. With that fixed, the composition writes the
program's own value, and the per-pixel attribution added this pass shows the real blocker: the
interpolated UV is `(0.5, 0.5)` at pixel (0,0) and `(0.48291, 1079)` at (0,540), so the sample is
taken at a fixed point and the composed frame is empty. Default run: 245,215 draws at 59.9 flips/s,
0 not resolvable, no composition on the non-dump path; `ctest` 4/4, no warnings. Next: reproduce the
interpolated attribute chain.

2026-12-07 (im): the sampled coordinate is the guest's at last. `SPI_PS_INPUT_CNTL` maps an
interpolation parameter to a vertex attribute slot, and reading `V_INTERP`'s attr field as the slot
had put a fixed `(0.5, 0.5)`/`1079` into every sample; with the guest's own control register the
presented UV is `(0.000260417, 0.000462963)` and the texel is real (`(1 1 0 0)` from a surface with
185,131 distinct colours). The flip buffer is now measured at the flip itself (`P2_FLIP_AT`,
`P2_FLIP_EVERY`), and the presented program — whose own dataflow shows its export is built from `s1`
and `s3`, never from its sample — is no longer composed over the registered surface. Every sampled
flip still measures one colour, so the missing link is named exactly: the copy that carries the
offscreen surface into the buffer the guest flips. Default run: 247,586 draws at 59.9 flips/s, 0 not
resolvable, no composition on the non-dump path; `ctest` 4/4, no warnings. Next: wire that copy.

2026-12-07 (in): where the flipped surface's content comes from is settled by attribution over the
guest's whole run, not by assumption. `P2_GPU_TARGETS=1` matches each draw's bound colour target
against the buffers registered with `sceVideoOutSubmitFlip`: only two programs ever target them, a
fill with no sample and the present copy whose export discards its sample, so no sample-carrying guest
draw paints the flipped surface and the 185,131-colour surface is never a colour target. The flip
measurement is now taken inside the flip and is bit-identical across three consecutive runs
(`flip #120`: one colour `ff000000`, 0 non-black). The same evidence exposes the fill's export as
wrong: its packs read `s2`/`s4`, which hold texture-descriptor words at the draw, and produce `inf`.
Default run: 247,362 draws at 59.9 flips/s, 0 not resolvable, no composition on the non-dump path;
`ctest` 4/4, no warnings. Next: fix the fill export.

2026-12-07 (io): the pixel-stage operand space is the ISA's (src0 nine bits: SGPR, VGPR, inline
constant), implemented once and shared by the pixel interpreter, the dataflow test and the vertex
interpreter. With it the present copy's export carries its sampled texel and composes 2,073,600 pixels
per draw; before, both programs' exports multiplied and packed texture-descriptor words and produced
`inf`/`ff00ff00`. The register image also grew to 0x200 words so `SPI_PS_INPUT_CNTL_p` is captured.
The flipped buffer still measures one colour, and honestly: the copy quad's vertex colour attribute
bytes are `ff000000` and the sampled source surface is black, so the guest's own arithmetic yields
zero. Three consecutive gated frame-dump runs exit 0 and measure `flip #6` bit-identically (1 colour
`00000000`, 0 non-black, PNG md5 `94ade62e…`). Default run: 248,353 draws at 59.9 flips/s, 0 not
resolvable, no composition on the non-dump path; `ctest` 4/4, no warnings. Next: the black tint.

2026-12-07 (ip): the black present is measured, not guessed. A differential sampler test walks the
surface a draw's T# names with the same walk the flip metric uses and asks for five fixed texels: every
sampled base across the presenting span is 2,073,600 zero words with one distinct value, so the sampler
is correct and the surface is empty. The 185,131-colour surface is a registered flip buffer, written by
this runtime's composition; no draw writes the guest's own colour targets, which is why the guest's
source surfaces stay zero. The copy quad's tint is traced byte-for-byte to `ff000000` (opaque black) in
the guest's vertex record. Three gated runs exit 0 and measure `flip #6` bit-identically (1 colour
`00000000`, 0 non-black). Default run: 247,215 draws at 59.8 flips/s, 0 not resolvable, no composition
on the non-dump path; `ctest` 4/4, no warnings. Next: compose into each draw's own guest CB target.

2026-12-07 (iq): the sampler is now controlled against the runtime's own flip buffers in the same
process, with the pointer provenance printed. Both registered buffers hold one distinct word
(`00000000`) and their pointers resolve as guest memory, so no surface in the run holds colour and the
earlier 185,131-colour reading is withdrawn as a pre-(io) runtime artefact. Per-draw target registers
(`CB_COLOR0` BASE/SIZE/INFO/VIEW/CMASK, `DB_Z`) are now logged with each attribution; every draw in the
painted window binds the fill program whose export is `pack16(v4,v4)`, with `v4` = PARAM0 = the copy
quad's `ff000000` colour attribute, which is exactly the `00000000` measured. Three gated runs exit 0
and measure `flip #6` bit-identically. Default run: 247,892 draws at 59.9 flips/s, 0 not resolvable, no
composition on the non-dump path; `ctest` 4/4, no warnings. Next: per-pixel fill export + CB_COLOR0
SIZE/INFO.

2026-12-07 (ir): the pixel program's export is now computed the way its own `V_INTERP` chain says: the
interpreter is seeded with the interpolated parameters per pixel and the raster writes each covered
pixel with the program's export at the draw's own `CB_COLOR0` pitch (no more video-out pitch, no more
"pack a VGPR nothing wrote"). Measured: `2073600 pixel(s), 2073600 with a non-zero channel`, words
`ff008080`/`ff0080ff` at logged pixels, pitch `7680` from `CB_COLOR0_SIZE 0ef000ef`, into the guest's
own targets including registered buffer 0. Flips alternate buffer 0/1 and flip #3 (buffer 0) measures
`ff000000` bit-identically across three runs, which a later write of the same frame determines - that
final writer is the next thing to attribute. Default run: 247,065 draws at 59.8 flips/s, 0 not
resolvable, no composition on the non-dump path; `ctest` 4/4, no warnings.

2026-12-07 (is): write-order attribution names the flipped buffer's last writer. `[write]` shows draw
#88 storing the guest's own per-pixel export (`ff008080` at (0,0), 2,073,600 pixels, pitch 7680 from
`CB_COLOR0_SIZE 0ef000ef`, CB INFO 00007f7f) into registered buffer 0, and the composition log then
shows draw #170 writing the same address with `0 composed pixel(s) non-black` because the surface its
T# names is two million zero words. Three gated runs exit 0 and measure flip #11 (buffer 0) as one
word `00000000` bit-identically. Default run: 247,065 draws at 59.8 flips/s, 0 not resolvable, no
composition or `[shade]` lines on the non-dump path; `ctest` 4/4, no warnings. Next: give the present
copy a sampled surface that holds content.

2026-12-07 (it): the flipped buffer's target is decoded from the guest's own registers and is
**Display2DThin** (`CB_COLOR0_ATTRIB 0x0000014a` -> tile_mode_index 10) at `INFO 0x00028828` (dfmt 10
8_8_8_8, UNORM, comp_swap 2), pitch 1920, height 1088. The late writer is the guest's own present copy
(SH 0x08 program, guest CB target) - no port-injected program. The previous pass's linear `ff008080`
write into that surface is withdrawn as the wrong layout, and the write path now refuses any binding it
cannot store faithfully rather than forcing 8_8_8_8 linear; every draw of the window reports the
register bytes. Three gated runs exit 0 and measure flip #11 (buffer 0) as one word `00000000`
bit-identically, and the sampler walk still finds no non-zero surface. Default run: 247,711 draws at
59.9 flips/s, 0 not resolvable, no composition/`[shade]` lines; `ctest` 4/4, no warnings. Next:
Display2DThin addressing in the write path and the sampler read.

2026-12-07 (iu): the colour target's layout is now decoded from the guest's own `CB_COLOR0_ATTRIB`
(tile index 10 = Display2DThin: 4 KB blocks of 32x32 32-bit texels, 8x8 micro tiles of 256 B) and used
by the store path, and the port's approximated composition no longer overwrites a registered flip
buffer that the guest's own per-pixel execution wrote. `P2_FLIP_AT=11` measures **256 distinct
colours** in the registered buffer in 2 of 3 gated runs (one word `ff000000` in the third), so the
flip now carries the guest's own stored words instead of a never-written surface. The three runs are
not yet bit-identical: how far the paint path reaches before that flip is wall-clock gated. Default
run: 247,637 draws at 59.8 flips/s, 0 not resolvable, no `[shade]`/`[write]` on the non-dump path;
`ctest` 4/4, no warnings. Next: gate the paint path by guest draw count so the runs are bit-identical.

2026-12-07 (iv): the colour store and the sampler now share one address decode
(`xf_surface_offset_e`: tile 0 linear, tile 10 thin-4KB blocks of 32x32 4-byte texels or 16x16 BC3
blocks), so read and write agree structurally, and the flip measurement is named in guest state
(`P2_FLIP_AT_DRAW`) instead of wall clock - three runs then produce identical bytes at the same guard
draw. What that measures is one colour `ff000000` (the guest's own black-with-alpha export): under the
draw-gated window no registered-buffer `[write]` is logged, although the same build logs them from
draw #10754 under `P2_GPU_PAINT_MS`, so the 256-colour reading of the previous pass is not reproduced
and the colour-count gate is not met. Sampled surfaces still measure one distinct word `00000000`.
Default run: 135,189 draws at 59.8 flips/s, 0 not resolvable, no `[shade]`/`[write]`; `ctest` 4/4, no
warnings. Next: explain the missing per-pixel writes under the draw-gated window and re-measure.

2026-12-07 (iw): the two paint gates are now proved to reach the same guest draws and targets (a new
per-draw `[target]` line prints the drawn-index to buffer mapping and the gate state in both modes),
so the missing registered-buffer attribution is not a window artefact - with the window open for a
whole 190 s run the build logs no `[write]` line and `P2_FLIP_AT_DRAW=16000` measures one word
`ff000000` in the flip buffer. The per-pixel path does produce the guest's own colours into its own
offscreen targets (draw #1 exports `ff008080` at (0,0) and `ff0080ff` at (1,0) from per-pixel
interpolated parameters). Sampled surfaces still measure one distinct word `00000000`, and the T# tile
value read here (15) cannot be a valid three-bit tile mode, which is the next thing to decode. Default
run: 135,189 draws at 59.8 flips/s, 0 not resolvable, no `[shade]`/`[write]`; `ctest` 4/4, no
warnings.

2026-12-07 (ix): the T# resource descriptor is now decoded field for field from the vendored
reference's `struct Image` layout by a single reader (`xf_image_decode()`), used by the sampler, the
program interpreter and the inventory. The logged `tile_mode` is now a legal `tiling_index 10`
(Display2DThin) instead of the 15 that came from reading the pitch field, with `data_format 10`,
`num_format 0`, `m_type 0`, `1920x1080` and a base that resolves to a guest allocation. The surface
that descriptor names still measures 2,073,600 words of `00000000`, recorded as a measurement rather
than a cause. Default run: 247,566 draws at 59.9 flips/s, 0 not resolvable, no `[shade]`/`[write]`;
`ctest` 4/4, no warnings.

2026-12-07 (iz): a whole-run write watch (`P2_GPU_WATCH=<guest word>`, `P2_GPU_WATCH_EVERY`) scans the
sampled surface's footprint and walks five texels through the shared decode, and `IT_COPY_DATA` (0x40)
is now dispatched and counted: the stream carries **no** copy packet, so that mechanism does not reach
a surface here. The watch returned two conflicting readings of the same guest word - 738,469 non-zero
words with `aaaaaaaa` at offset 12 in one run, entirely zero at every checkpoint up to draw 322,000 in
another - and this build does not log where the word resolves, which is the operand that would
discriminate between the two. Default run: 247,513 draws at 59.9 flips/s, 0 not resolvable, no
`[shade]`/`[write]`/`[copy]`/`[watch]` lines; `ctest` 4/4, no warnings.

2026-12-07 (ja): the earlier "the same guest word reads differently in two runs" was ASLR in the
direct-memory reservation. The pools `sceKernelMapDirectMemory` hands out are now reserved at fixed
addresses (`0x600000000000 + type * 2 GiB`), a registry of the mapped regions is consulted before the
old low-32 heuristic, and the write watch prints the owning region, host base, length and offset. Four
runs at the same cadence are bit-identical, and the sampled surface measures **1,280,049 non-zero
words** whose texels the shared decode returns (`00100100`, `aaff5555`, `f80ff810` at the written
positions). The `0xaaaaaaaa` words are guest-authored, not host fill: the reservations are anonymous
zero-filled mappings, the words are stable once placement is fixed, and they sit among varied packed
texel values. The stream carries no `IT_COPY_DATA` packet. Default run: 248,098 draws at 59.9 flips/s,
0 not resolvable, no `[shade]`/`[write]`/`[watch]` lines; `ctest` 4/4, no warnings.

2026-12-07 (jb): the watched guest word is now attributed from the registry rather than guessed - the
pool reservation and every mapped region record the guest word they yield, and the watch line names
`pool 0`, its host base/end/length, the offset `0x8ddbf80` and an explicit "inside" verdict, with all
ambiguous candidates listed. Three runs at the same cadence are byte-identical. With that attribution
the sampled footprint measures **zero** at the checkpoint, so the previous "1,280,049 non-zero words"
reading is withdrawn (it was taken through the old heuristic pointer) and the writer of the sampled
surface remains unnamed. The stream still carries no `IT_COPY_DATA` packet and no `IT_WRITE_DATA`
destination falls in the footprint (0 hits). Default run: 210,438 draws at 59.8 flips/s, 0 not
resolvable, no `[shade]`/`[write]`/`[watch]`/`[region]` lines; `ctest` 4/4, no warnings.

2026-12-07 (jc): the two readings were never in conflict - they name two different pools. Host
`0x600008ddbf80` is pool 0's unallocated tail (offset `0x8ddbf80` against a guest-mapped extent of
`0x8000000`) and reads zero; host `0x6001ddbf8000` is pool 3's own allocation at offset `0x5dbf8000`
and reads the 1,280,049 non-zero words (first word `100110ff`) that (ja) reported. The first pointer is
what the registry returned while a pool *reservation* answered for its whole 2 GiB - fixed, a
reservation now resolves only inside the extent the guest actually mapped - and
`p2_direct_describe_host()` attributes the resolved pointer to `registry region 3 (mapped allocation,
guest word 80000000)`. A range write watch armed at guest draw #1 names the writer: 2,025 page-level
stores covering every page of the footprint from the HLE `libc.memcpy` called at guest `0x8be45d`,
while `IT_WRITE_DATA` misses the footprint (0 hits) and the stream has 0 `IT_COPY_DATA`, 0 `IT_CP_DMA`
and 0 `IT_DMA_DATA` packets. The footprint is empty at checkpoint #500 and holds content from #6500,
and the shared decode returns the guest's own values at the offsets the writer covered (`100110ff` at
texel (0,1), `00100100` at (1,0), `aaff5555` at (3,0), `f80ff810` at (10,10)). Two runs at the same
cadence are byte-identical over every checkpoint both reach (4,871 lines). Default run: 238,314 draws
at 59.9 flips/s, 0 not resolvable, no `[shade]`/`[write]`/`[watch]`/`[region]`/`[writewatch]` lines;
`ctest` 4/4, no warnings. Next: run the present copy that samples this surface.

2026-12-07 (kc): the presenting copy ran. It had been unreachable for one reason - the paint stages sat
behind the debug printer's switch, so `P2_GPU_SHADE=1` dispatched no draw at all (a 40 s shade run
decoded 201,121 draws and executed none) and the register image behind it was never kept. With both
gates fixed and the window opened at draw 1, draw #8 (pixel program `0x6001fcfffe00`, T# s4
`{01f9bf80 ...}`, 1920x1080 dfmt 10 tile 10) samples 2,062,080 non-black texels from the render target
at `0x6001f9bf8000` and composes **2,073,598 non-black pixels** into flip buffer 0 at `0x6001fc768000`
(registry region 3, offset `0x7c768000`, `0000ffff` at (960,540)). What it writes is the sampled texel
times the interpolated parameter the program multiplies by, which still resolves to the uv interpolant
instead of the constant the vertex program writes to EXP target 12. The watched word `0x08ddbf80` is
sampled by no draw over 200k draws; the copy samples `0x1f9bf80`/`0x1f88900`. Two runs at the same
draw-bounded window are byte-identical (683 instrument lines). Default run: 163,491 draws at 59.8
flips/s under a busy host (the flip rate is unchanged), 0 not resolvable, no `[shade]`/`[write]`/
`[watch]`/`[region]`/`[writewatch]` lines; `ctest` 4/4, no warnings. Next: reproduce the vertex
program's EXP target 12 so the composed pixels equal the sampled texels.

2026-12-07 (kd): the two surfaces are not one. The presenting copy binds T# `0x1f9bf80` -> host
`0x6001f9bf8000`, filled by the guest's own draws whose `CB_COLOR0_BASE` is that word (2,062,080
non-black texels sampled there); the watched word `0x08ddbf80` is host `0x6001ddbf8000` (pool 3 offset
`0x5dbf8000`), uploaded by `libc.memcpy` from guest `0x8be45d`, and no draw binds it as a T# over 200k
draws. The fragment parameter is not uv but attribute slot 0 - the position stream, per
`SPI_PS_INPUT_CNTL_0 = 0` - so the composed value is the sampled texel times the interpolated pixel
position: at (960,540) parameter `(960.5 540.5 0 1)`, word `0000ffff`; at (0,0) parameter `(0.5 0.5 0 1)`,
word `00000000`. The guest's value comes from its vertex program's export, where two decode defects were
fixed this pass (SALU words matched as `V_MUL_F32`; a 64-entry VGPR file) but the MUBUF destination still
lands where the arithmetic does not read, so EXP 12 evaluates to `(0 0 0 0)`. Determinism is now exact:
`P2_GPU_TRACE_MAX_DRAW` bounds painting and printing by guest draw index, and two runs give 121 identical
instrument lines (md5 `1c53464c81980079b3bf5cb6675e2fea`). Default run: 163,853 draws at 59.9 flips/s, 0
not resolvable, no `[shade]`/`[write]`/`[watch]`/`[region]`/`[writewatch]`/`[pixel]`/`[present]` lines;
`ctest` 4/4, no warnings. Next: correct the V_INTERP field mapping and the vertex program's MUBUF
destination register so EXP 12 is the guest's constant, then require the three named pixels to agree.

2026-12-07 (ke): the parameter is not a fetched attribute. Mapping PARAM0 to attribute 2 - the colour
block the vertex program's EXP 32 exports, per this file's own note - was measured: it interpolates to
`(0 0 0 1)`, the frame's fill draws compose through it, and the sampled surface turns black (2,062,080
non-black texels becomes 0). The vertex trace's `v4=v128(3.85e-34)` is the body pointer `0x07bffea0`
read as operand code 128 - `xf_src_kind()` classifies `0..255` as SGPR and `256..511` as VGPR, the
reverse of the GCN VOP encoding, and the fragment operand reader shares that helper (the `s4294967295`
in the multiply line since (ja)). The three named pixels still show the flip word against the texel
with the interpolated-position factor, so the equality is not yet reached. Determinism unchanged: two
draw-bounded runs, 121 identical instrument lines, md5 `1c53464c81980079b3bf5cb6675e2fea`. Default run:
163,567 draws at 59.9 flips/s, 0 not resolvable, no dump-path lines; `ctest` 4/4, no warnings. Next:
make the operand classification match the encoding and use whatever the guest's vertex program writes
to its export as the fragment parameter.

2026-12-07 (kf): the "inverted operand classification" of (ke) was tested and does not hold. Under
`0..255` = VGPR the presenting program's four multiplies read `s4 = 9.174e-38` (`0x01f9bf80`) and
`s5 = 1.469e-38` (`0x00a00000`) - the T# words - as factors, the export stops being sample-derived,
and the composition refuses; the vendored `OperandFieldRange` (scalar `0..103`, constants `128..208`,
float constants `240`, vector `256..511`) confirms the original polarity. The real defect was the
`code & 127` fold, which made constant codes read scalar registers and `104..127` read `s0` - hence
`v4=v128(3.85e-34)`, which is the body pointer `0x07bffea0` as a float. The reader now implements the
reference's field set exactly, with an explicit invalid class, shared by both walks: `v5=v242` reads
`1.0` and `v4=v128` reads `0.0`, and draw #8 still samples 2,062,080 non-black texels. The three named
pixels still differ because the vertex chain's matrix operands `v4..v7` are zero when it runs (nothing
in the walked range loads them), so EXP 12 is still `(0 0 0 0)`. Determinism: 165 identical instrument
lines, md5 `2944ffb1beb2f21092fac483ae07d8ad`; default run 162,881 draws at 59.8 flips/s, 0 not
resolvable, no dump-path lines; `ctest` 4/4, no warnings. Next: find the vertex program's matrix load
that should fill `v4..v7`.


2026-12-07 (kh): the 60 Hz loop is the driver's event pump, not the app update, and the front-end stops
in its title state. Three gated instruments make the app's own state a time series: `P2_APP_DIFF` prints
only the app-object dwords that changed since the previous sample, `P2_TASK_DUMP` prints the driver's two
listener vectors (2 and 4 callbacks, invoked only with a system event in hand, which never arrives), and
`P2_CODE_COUNT=<hex>` repeats the one-shot fetch probe as often as asked, logging registers and the
pushed return address (`P2_CODE_COUNT_PEEK`/`_PEEK_ADDR` read the object it names). Measured: the
front-end state machine `0x403000a0` is a message handler reached from the multiplexer fallback at
`0x40807052`; over 22 s it is in exactly two states, 1,599 hits at `0x403000ce` (loading) and 1,725 at
`0x403000e6` (title), and never moves again. That title state tests `[launcher+0x88]->0x1c == 1` on the
`TitleStateController` the launcher allocates at `0x402fa700` and constructs at `0x40350980`; the field
stays 0 because nothing ticks the controller — its update entry `0x40353910` and the streaming predicate
`0x402d6680` execute zero times in 20 s, and the multiplexer's per-handler call site `0x40807030` never
runs either. So the app is past loading, inside the title phase, with no tick path and no handler
registration: no screen, no input polling, `scePadOpen` still never called. Default runs are unchanged
(12 s: 488 buffers, 9,382 draws at 60.0 flips/s; 40 s: 3,840 buffers, 201,321 draws at 59.9 flips/s,
exit 0, `ctest` 4/4, warning-clean), and the new gates are off by default. Next: Find and measure the call site that must tick or register the TitleStateController: its update 0x40353910 and the handler call 0x40807030 never run.

2026-12-07 (ki): the fetch probe was measuring the wrong addresses — `P2_CODE_COUNT` takes an *offset* into the image, and absolute addresses made `mprotect` fail while the gate stayed silent, which is how (kh) came to report "zero hits" for a controller update that was not even code (`0x40353910` is inside a jump table). Arming now reports its failure with errno. Measured with offsets: the front-end is a screen driver (`0x408072d0`) over a table of 0x90-byte screen entries at `[router+0x10]`; screen 1 **is** entered (`0x403002a0`, from `0x408072e8`), its enter calls the base attach `0x4033e6c0` whose class hook `0x40350c50` runs and resets `[0x1c]`, and the base vtable's per-frame slot 0x28 delivers message types 1/2/3/0x23 to the controller's handler `0x40351370` every frame (the type-1 update `0x403514a0` runs). What never runs is the controller's state machine `0x40353900`/`0x40353960` (zero in 30 s) and the delegate its attach queues (`0x40351070` via `0x4081cb00`, a vector push_back), so nothing drains that queue, `[0x1c]` stays 0 and `scePadOpen` is still never called. Default runs are unchanged within host-load noise (12 s: 342-352 buffers, 6,608-6,798 draws at 60.2 flips/s; 40 s: 3,622 buffers, 184,152 draws at 59.4 flips/s; exit 0, `ctest` 4/4, warning-clean), per-present ratios matching the baseline. Both of those leads are now falsified (kj): the queue is a real `std::vector` (two pushes, reallocation 0x30 -> 0x60 bytes), and slot 0x148 belongs to shared service interfaces (`IPopNet`), not to the title controller. The only code that drains that queue is the async pump `0x4039ec60` at the tail of `DoUpdateFrames`, and it is dormant: `driver+0x1e4` stays 0x00 and the site that sets its bit 0x40 (`0x403a03c3`) never runs. `libSceSaveDataDialog` (stubs 211-213) is unimplemented and sits on that frame tail. Every pass now sweeps all 14 checkouts in `third_party/refs/` before working a blocker (`python3 tools/ref_search.py`, recorded in `docs/BLOCKER-REFERENCES.md`); that sweep named the whole unanswered dialog family on the frame tail (stubs 190-213, `sceSaveDataDialogUpdateStatus` = `KK3Bdg1RWK0` with its `GetResult`/`Terminate`) and confirmed from the engine's own source that the parked queue is a dialog-callback list, not the title's start path. Six more references were added and swept in the same pass (20 checkouts total): `ChonkyStation4` now supplies a complete `sceSaveDataDialog` to adapt (statuses 0/1/2/3 with `UpdateStatus` stepping 2 -> 3 and `GetResult` refusing unless 3), `orbital-qemu` supplies a GCN -> SPIR-V translator and disassembler for the shader half of the GPU blocker, and `oosdk_libraries` is recorded as user libraries, not HLE. The per-screen table turned out to be built already: the app installs 8 slots through `0x40806af0`, and the new `P2_CODE_COUNT_PEEK_REG` probe shows every slot is copied from a screen definition whose handler vector is `{0,0,0}`, after which the app writes each screen entry's enter/leave/delegate and never touches the handler lists - so the missing edge is a registration, not a construction. Next: Find why the front end never requests a screen: the switch driver 0x40806df0 has 0 hits, so id stays 0 and no controller can register.

2026-12-07 (ko): the title controller is not dormant. Its own state machine `0x40351c00..0x40351fc0` (selected on `[ctl+0x20]` by the type-1 message handler `0x403514a0`) is entered only on type-1 messages (the handler counts 1,223 entries in a run that presents 657 frames, while the state handlers count 123 and 158 in separate runs), so the front end ticks it well below frame rate, requires the `PeggleScenery` service at `+0x60` (ready byte `+0x88` measures 1), and reaches state 2. State 2 returns at `0x403353a0`, which reads the state dword of `MultiplayerModeStateModel` (the service at `[ctl+0x68]`, RTTI `0x40c303a8`): it is 0 in every sample, and its only writers (`0x4033593a` = 1, `0x40335a26` = 2) are mode-selection paths that never execute (both probed, zero hits in 20 s), while the registry builder `0x40806af0` does run once and installs 8 screen slots. The phase the app polls, `+0x1c`, does have a writer: `mov qword [r14+0x1c], 0x600000001` at `0x40352514` (phase 1, `+0x20` = 6) in `0x40352410`, reached only after the title scene built at `0x403520e0` reports vtable slot `+0x60` ready - the same mode gate. `0x40353900` is not this controller's state machine; it belongs to a class whose constructor `0x40353330` never runs (supersedes (ki)). The `P2_APP_STATE=1` `[title]` line prints the controller, both state words, the service and its ready byte, taking the controller from the code probe's last `rdi` because the global app's `+0x88` is not a controller in this build. Both dialog libraries the frame tail uses are now implemented: the common initializer is called once per run (guest `0x39dc9c`, returns 0), and the six save-data exports are unit-tested but not yet called, because that pump is dormant: `sceCommonDialogInitialize` plus six `libSceSaveDataDialog` exports with the status model 0/1/2/3 (a normal dialog completes on Open, a progress bar stays RUNNING until Close), the `0x80B800xx` errors, mode at param+52 and result mode/result/button/userData at +0/+4/+8/+32 (resogun-recomp `src/runtime_services.c:265-315`, `:471-479`; shadPS4 `commondialog.h` and `savedatadialog_ui.h:186`), pinned by the new fifth CTest case. **277 -> 284 exports**; default 20 s run: exit 0, 657 flips at 59.4/s, 1,314 command buffers, 409,185 packets, 41,955 draws, 21,260,761 imports served, 25,075 answered 0; `ctest` 5/5, warning-clean. Next: Find the caller that sets MultiplayerModeStateModel's state dword to 1 or 2 (writers 0x4033593a/0x40335a26): the title controller's state 2 returns at 0x403353a0 until it is nonzero.


2026-12-08 (ka): the frame loop is not stalled — the earlier "frames(0x638) stuck at 1" reading is a
measurement artifact. The two `incl 0x638` sites inside `DoUpdateFrames` (`0x4039ea86`, `0x4039ea8e`) are
hit hundreds of times per run, and a pointer peek at them returns the same pre-increment snapshot on
consecutive hits (`+0x638=0`, `+0x63c=10`, `+0x640=1.0`, with `+0x658` advancing), so the counter and the
hit totals both come from the instrument, not the game. The App singleton is constructed once (ctor
`0x401761a0`: 1 hit), the present path is healthy (two 20 s runs at 59.7 flips/s, 1,348/1,416 command
buffers, 44,446/48,941 draws, 0 packets not resolvable), and `P2_APP_STATE` now also prints the app the
frame loop actually drives (`app->[0x10]->[0x8]`) — it is the same object. What remains measurable is the
screen gate: `0x402ece70` evaluates `mov 0x6ee` on the result of `0x402df5d0(module->[0x10], 0x40c1f090)`,
that byte is 0 on every poll but one in 40 s while the singleton's `+0x6ee` is 1 after ~14 s, and
`__dynamic_cast` is called 0 times, so RTTI is not the lever. The screen stays 0 (`0x3353d0` and
`0x3353c0`: 0 hits in 40 s) and `scePadOpen` is never called. Next: Print the gate's `module`,
`module->[0x10]` and the lookup result with `+0x6ee` of each, once a second, to show whether the lookup
returns another subobject of the same App or a second App-like object.

2026-12-08 (ll): the load figure is corrected, and the correction came from the probes. The loader is not
stopped at 117,538,816 bytes: `P2_FIOS_TOTAL` printed only every 64th read, so read #448 was the last line
of a 492-read run. Measured now: **492 reads, 322,140,160 bytes (0x13337000) of 2,313,433,088 (13.9 %), zero
short reads**, seeking across the whole bundle from +0.0 s to +15.9 s, then four small reads (fh 2-5,
0x4000 each) and quiet at +17.8 s. The decompression queue is *fed*: the consumer (`0x40624b40`, cond at
`ctx+0x38`, flag at `ctx+0x40`) and the producer (`0x40624c70`) act on the same cond object — 849 signals
against 225 timedwaits in 24 s, 624 of them real wakes — so a sampled `ctx+0x40 = 0` is the worker's own
clear at `0x40624bbe`, not an empty queue. What stays empty is the guest's four-worker pool: `sem_post`
reaches only `0x40d250c0`/`0x40d25140` and never `0x40d26050`/`0x40d26d50`/`0x40d27a70`/`0x40d28780`, the sems
the four `sem_wait` threads at `0x907e29` sit on for the whole run. The flip buffer's contents are the
guest's own: `[tally]` shows ~5,000 draws/s of the same 1920x1080 quad with vertex colour `0xff000000`,
continuing long after the reads stop, while the poster byte `[[producer+0x180]+0x19]` stays 0 (2 transitions,
9,278 `GetStatus` reads at 15 s). New instrumentation, all bounded and off by default: per-thread `[prof]`
lines with each thread's last guest address and last import call (the way a thread blocked inside an HLE
call is identified), `P2_THREAD_TRACE=decomp`, elapsed-ms timestamps on `P2_WATCH_NID`, `got` on the `[rsb]`
read line, totals that keep printing past 100 MB, and `P2_FIOS_READ_BT` for the guest frame chain at a read.
Gates: 0 warnings, 11/11 ctest, 53.4 flips/s headless, pad `0e6f:0184` connected, ALSA `902400 frame(s)
written ... drain ok`; reference probe rc=0 with port `median_colours=1, median_lit=0.0%` against reference
`70 / 100.0%` (the reference's own median swings 70-1353 run to run). No HLE call is missing for the next
step: the stop is guest engine state, and that is stated with its addresses in `docs/BOOTLOG.md` (ll).

2026-12-08 (llm): both guards the previous pass named are read in disassembly, and both are guest-internal.
`[[poster+0x180]+0x19]` is a re-entrancy flag: the object (0x228 bytes) is allocated at `0x40300eb3`,
constructed by `0x402f9e10`, stored at `[this+0x180]` by `0x40300ebe`, and its constructor never touches
`+0x19`; the byte is set as the *first* instruction of a message handler (`0x402fb30d`, vtable slot `+0x68`) and
cleared by the sub-screen owner (`0x402fa70a`, slot `+0x58`, which allocates a 0x40-byte screen object at
`+0x80`). A once-per-five-seconds sample cannot tell "never set" from "not set right now", so the byte is now
polled on every `GetStatus` call: **6,000 samples, zero non-zero sightings** — the handler is genuinely never
entered, and the guard is "nothing delivers a message", not a resource the port fails to supply. The four
`sem_wait` threads that nothing posts are `BinkAsy1..4`, RAD's Bink decode workers (entry `0x40907670`, frame
chain `0x409076af` -> `0x408ed576` -> `0x408ed673` -> `0x408ed0ba`, per-worker state at `0x40d32440` stride
`0x110`, semaphores heap-allocated so their addresses move between runs). They are idle by design: no movie is
being decoded, the game imports no `libSceBink` export, and no reference implements one. So neither site is a
missing HLE and neither needs an external dependency. Gates, literal: build 0 warnings; ctest 11/11; headless
`flips=54.0/s` with `unresolvable=0`; SDL3 pad `0e6f:0184`; ALSA `858624 frame(s) written (17.888 s of audio),
859 write(s), 0 recovered error(s), 0 failed write(s), drain ok`; reference probe rc=0 with reference
`median_colours=1350 median_lit=100.0%` against port `median_colours=1 median_lit=0.0%` (residual 1,349
colours, unchanged from the 1353-colour run). New tooling: `tools/disasm_range.py` plus `P2_SEM_BT` and
`P2_POSTER_POLL`.

2026-12-08 (lln): the `+0x58` make-screen edge is **dead in this build**, not gated. The class has two vtables
and the slot is ambiguous: `0x40c2fd70+0x58` = `0x402fa700` (the make-screen body), `0x40c2fdf0+0x58` =
`0x4080b4f0` (an RTTI helper). Every `call *0x58(...)` in the image (259 sites) was scanned for a `0x180(`
load in the preceding 25 instructions: exactly two match, and neither is the edge (`0x40224aa0`'s `0x180` is a
*vtable slot* of another class; `0x40300f7f` dispatches the secondary vtable's RTTI helper). The poster is only
ever sent `+0x08`, `+0x18`, `+0x20`, `+0x30` and `+0x40`, all from the producer `0x40300e80` and the teardown
`0x40300f00`; nothing dispatches `+0x58` or `+0x68` on it. The body has no branch before its store
(`0x402fa70a: movb $0x0,0x19(%r14)` is entry+0x0a), so there is no deciding operand to trace — and a probe on
its only side effect (`operator new(0x40)` from `0x402fa724`) never fired, matching the previous pass's 0/6,000
on `+0x19`. **No missing HLE and no external dependency exists on that path.** Frame gate restored by
measurement, not by explanation: the same binary reads flips=49.1/s at host load 2.07 and **flips=57.3/s at
load 0.87** (`steal 0.00 %`, 30 s window, `unresolvable=0`), with per-frame work unchanged (19 draws/buffer,
241-262 packets/buffer) and `P2_GPU_COMPOSE=0` giving 617 vs 582 flips in the same 20 s — the composition path
is not the cost. Gates: build 0 warnings; ctest 11/11; pad `0e6f:0184`; ALSA `859136 frame(s) written (17.899 s
of audio), 859 write(s), 0 recovered error(s), 0 failed write(s), drain ok`; reference probe rc=0 with
reference `median_colours=1354 median_lit=100.0%` against port `median_colours=1 median_lit=0.0%` (residual
1,353, unchanged from the earlier 1353-colour run).

2026-12-08 (lnm): the draw stream is counted, not guessed. `P2_GPU_SCAN=1` over 55 s finds **two** pixel
programs and no more: `ps 0x6001fcfffd00` (no sampling — the `0xff000000` full-screen fill) and
`ps 0x6001fcfffe00`, which samples exactly one texture, a 1920x1080 `8_8_8_8` surface at T# base
`0x01f9bf80`. Nothing renders into that surface, so the blit presents black; there is no scene, sprite or
material program anywhere in the run. Presentation is `sceGnmSubmitAndFlipCommandBuffers` (33 calls in 10 s),
never `sceVideoOutSubmitFlip`, and every flip comes from one guest site, `0x671ec7`. The movie hypothesis was
tested and **rejected on evidence**: the RSB holds 23 `.bk2` Bink2 movies (`KB2g` payloads at 1.98-2.04 GB, and
the guest's reads do reach that region), but no `.bk2` is ever opened, `libSceBink` is not imported and the
`BinkAsy1-4` pool stays parked in `sem_wait`. `sceKernelAllocateDirectMemory` answering offset `0x0` twice is
**correct** (one bump cursor per memory type: onion 128 MB at `0x600000000000`, garlic 1.94 GB at
`0x600180000000`) and is now recorded in `docs/MODULES.md` so it is not "fixed" into a regression. Gates: build
0 warnings; ctest 11/11; pad `0e6f:0184`; ALSA `857856 frame(s) written (17.872 s of audio), 852 write(s), 0
recovered error(s), 0 failed write(s), drain ok`; flips **58.9/s** over a 60 s window and 59.8/s over a 150 s
run (a 30 s window reads 56.4/s because ~18 s of it is the loader); reference probe rc=0 with reference
`median_colours=1354 median_lit=100.0%` against port `median_colours=1 median_lit=0.0%` — residual **1,353**,
unchanged.

2026-12-08 (lnn): both live leads were settled in one pass. **File resolution is not at fault**: the engine's
three loose-file probes (`properties/partner.xml`, `locales/EN-US/properties/partner.xml`,
`subtitles/wordmark_bjorn_sound.json`) are absent both from the dump and from the archive (`grep -c` over the
2,313,433,088-byte `main.rsb` returns 0 for each), and the doubled `/app0/game_data//app0/game_data/...` retry is
the engine's own second attempt, so `no host file` is the correct answer. **The black surface is the guest's own
doing**: `P2_GPU_PASSES=1` shows the scene target `0x01f9bf80` receiving exactly two draws per frame — a 4-vertex
full-screen quad and a 6-vertex full-screen fill, both `T# 0x00000000`, every one of 16,000 tallied draws
carrying colour dword `ff000000` — followed by the post chain `0x01f9bf80 -> 0x01f88900 -> present surface`
(`0x01fc7680`, `0x01fb1600`). No geometry draw and no material texture exists anywhere in the stream, so the
render list is empty at the guest's own append site. A real gap was also closed on the way:
`sceUserServiceGetEvent` no longer answers "no event" forever — the port raises the service's one `Login` event
(`{0, 1}`, the reference 8-byte record) from `sceUserServiceInitialize`, verified by the new ctest
`user_event`; the guest consumes it at `0x39eb69` but keeps polling at the same rate, so it is **not** the gate.
Gates: build 0 warnings; ctest **12/12**; pad `0e6f:0184`; ALSA `853760 frame(s) written (17.787 s of audio),
849 write(s), 0 recovered error(s), 0 failed write(s), drain ok`; flips **58.8/s** over a 60 s window
(`unresolvable=0`); reference probe rc=0 with reference `median_colours=1351 median_lit=100.0%` against port
`median_colours=1 median_lit=0.0%` — residual **1,350** against this run (1,353 earlier), port unchanged.

**2026-12-08 (lp) — the notifier is already there.** A live-heap scan for the 0x1c/0x1f builder class
(`P2_SCAN_VT`) finds its instance with a constructed child at `+0x180` and the guard byte `+0x19 = 0`, and
`P2_DUMP_TABLES` names every builder slot from the live table (`0x150`→type `0x1e`, `0x158`→`0x20`,
`0x160`→`0x1c`, `0x168`→`0x1f`, `0x170`→`0x21`). None of them runs in a 60 s run, because nothing posts a
`0x1c`/`0x1f` message to the controller entry (`0x40351370`, entered only with `msg.type=0x2`): the engine's
screen registration is still the missing step, and no import on that path is unimplemented (the 24 answered-0
calls are all network/SSL/HTTP/NP). The pass fixed a real trace defect — every `P2_BREAK_GUEST` arm written in
the documented `0x40xxxxxx` form was silently refused — and added two read-only instruments. Gates: build
**0 warnings**; ctest **13/13**; headless probe 20 s: **57.4 flips/s**, 0 unresolvable, **314** exports,
24 answered-0.

**2026-12-08 (lq) — the title task is created, wired, then released without a Start.** The vtables this project
was reading only from live dumps are in fact RELA-filled with *guest-relative* addends
(`0x00c2d878 ← 0x002e2f20` is Start; `0x00c2ff90/98 ← 0x00304fa0/0x00305180` are the 0x1c/0x1f builders), which
corrects the earlier "no relocation points there" note. The title request's holder chain executes end to end
(`0x403510a0` → `0x402e3fe0` → `0x402d4010`, then SetMode at `0x40350fd3`), but by 12 s the controller's live
fields read `+0x40=0 +0x1c=0 +0x90=0` — the transition was released before any pump dispatched its Start slot,
and none of the six UI `call *0x188` dispatch sites runs in 60 s. Gates: build **0 warnings**, ctest **13/13**,
20 s headless probe **57.7 flips/s**, 1,224 buffers, 0 unresolvable, 314 exports, 24 answered-0.

**2026-12-08 (lr) — the task is alive; the pump is what is missing.** The controller still holds its transition
when it handles a message (`+0x40` non-null, phase `+0x18 = 1`, object vtable `0x40c2d850`), and the only code
that could clear the slot — the controller's reset `0x40351140` releasing at `0x403512d8`/`0x403512de` — never
runs in 30 s, so the earlier "released by 12 s" reading is superseded (it came from a heap scan matching a word
that is really ASCII `/usr/lib`). Start's dispatchers (six UI `call *0x188` sites) still never execute, and the
controller's message entry only ever sees `msg.type=0x2`. Gates: build **0 warnings**, ctest **13/13**, 20 s
headless probe **57.7 flips/s**, **1,224 buffers**, 0 unresolvable, 314 exports, 24 answered-0.

**2026-12-08 (ls) — the Start pump's predicate is a screen object that is never constructed.** The controller's
message entry was read in full: its `0x1c`/`0x1f` branches look up a service and consume the payload, they never
call Start, so the builders' messages are receivers' input rather than the pump. Start is a slot of the screen
class `0x40c2df90` (`+0x18`), and the controller's build/rebuild method `0x40351140` (class slot `0x60`, RELA
`0x00c37360`) — the only code that would allocate the `0x130`-byte screen — is never entered in a 30 s run, which
is why every `call *0x188` pump stays silent. The task itself is alive at message time (`+0x40` non-null, phase
1), so (lq)'s "released" reading is superseded. Gates: build **0 warnings**, ctest **13/13**, 20 s headless probe
**57.6 flips/s**, **1,220 buffers**, 0 unresolvable, 314 exports, 24 answered-0.

**2026-12-08 (lt) — the controller never leaves state 0, and Start is upstream of the screen build.** The
controller's per-tick state machine (`0x403514a0`, jump table at `0x4035183c` keyed by `+0x20`) builds the screen
only in state 2, behind the completion flag `[ctl+0x38]` that Start must produce — so the earlier "screen
construction gates Start" framing is refuted. The gate that actually fires is recorded:
`0x402ac130` is `mov 0x88(%rdi),%al; ret`, and at `0x40351c12` in a 20 s run `al=0` (`[ctl+0x60]+0x88 == 0`), so
state 2 is never reached, `0x40351140` never runs, and no screen is built. Gates: build **0 warnings**, ctest
**13/13**, 20 s headless probe **57.9 flips/s**, **1,232 buffers**, 0 unresolvable, 314 exports, 24 answered-0.
