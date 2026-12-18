# Architecture

### Import ABI: six registers, plus the guest's stack (dm)

A PS4 export can take more than six arguments; a seventh and later live in the guest's stack above
the call's return address. The trampoline therefore passes the guest's rsp with every import
(`target(index, a1..a6, guest_rsp, return_address)`, `src/boot/dispatch.c`), and an export reads a
stack argument with `p2_guest_stack_word(n)` (`src/boot/boot.c`). It is passed per call, never kept in
a shared slot: two guest threads serve imports at once. Because the trampoline now reserves 0x28 bytes
before calling, its hand-written unwind CIE describes `DW_CFA_def_cfa rsp+0x38`
(`src/runtime/modules/ehexcept.c`); a stale `rsp+16` gave an exception that unwound across an import
frame the wrong CFA and ended the run in `SIGABRT` ("the exception left the guest: no handler above the
throw", 2026-12-06). The 32-bit stack arguments the guest stores with a 32-bit move have stale high
halves, so an export masks what it reads.

### Completion delivery: events come from guest actions (dm)

There is exactly one way an event-queue wait returns: another export posted an event into that queue.
`sceGnmAddEqEvent` records the ident a queue waits for; `sceGnmSubmitDone` — the guest closing its
submission — delivers that ident; `sceVideoOutSubmitFlip` and `sceGnmSubmitAndFlipCommandBuffers`
present the buffer the guest named and deliver the flip event. No counter, timer, retry or stall
produces an event, so a wait that returns, returns because the guest did something.

## The decision: run the code, replace the system

Peggle 2 on PS4 is an x86-64 executable. On an x86-64 PC the only things missing
are the PS4 operating system and the PS4 GPU, so the port supplies those two and
executes the original code unchanged. There is no CPU emulation, no JIT and no
instruction translation.

Two upstream projects define this shape and this repository borrows from both:

- **[PS4Recomp](https://github.com/wie-project/PS4Recomp)** translates x86-64
  into ARM64 for macOS. Its CPU-side machinery is useless on an x86-64 target,
  but its *offline preparation* model, its analyzer/disassembler tooling, its
  shadPS4-format patch application and its `pkg/`-style separation of concerns
  are exactly the right structure.
- **[bbport](https://github.com/deadinside28/bloodborne_pc)** runs a PS4
  executable natively on x86-64 Linux/Windows: the eboot is flattened offline
  into an image, a small C runtime implements precisely the PS4 exports the game
  calls, and the GPU work is translated to Vulkan. That is this port's model.

Neither project's game-specific work transfers. What transfers is the skeleton,
the failure modes they already documented, and the discipline of implementing
one observed call at a time.

## Components

```text
                 offline (scripts/)                    at run time (src/, gpu/)
 ┌──────────────────────────────────────┐   ┌──────────────────────────────────────┐
 │ Game/CUSA00743/eboot.bin (SELF + ELF64)   │   │ p2probe: map image, jump to entry    │
 │   prepare.py ──► work/game_image.bin  │   │   loader/  SELF, program headers     │
 │              └─► out/image.json      │   │   runtime/ HLE modules (C)           │
 │ Game/CUSA00743/game_data/main.rsb (2.15G) │──►│     /app0 ──► game folder            │
 │ Game/CUSA00743/sce_sys/param.sfo          │   │   gpu/     PM4 + GCN ──► Vulkan      │
 │ patches/*.xml ──► patched image      │   │   launcher: settings, game folder    │
 └──────────────────────────────────────┘   └──────────────────────────────────────┘
```

| Path | Role | Status |
| --- | --- | --- |
| `scripts/prepare.py` | SELF → flat image + manifest, checksums | done |
| `tools/gameinfo.py` | dump inspection (param.sfo, SELF, ELF, libraries, RSB header) | done |
| `src/loader/` | SELF container and ELF64 program headers | done |
| `src/runtime/` | HLE: files (`/app0`), guest arena, threads, modules | partial (files, arena reserve) |
| `src/main.c` (`p2probe`) | validates a dump end to end, no game code executed | done |
| `gpu/` | command processor, GCN decode, shader translation, renderer | linked into the runtime: `libSceGnmDriver`'s submit exports hand the guest's DCB/CCB bytes to `p2_gpu_submit_resolved()` (`P2_GPU_BACKEND=1`) and the guest's own V#/T# descriptors name the vertex window and texture (ol); GCN translator still a stub, composer still presents |
| `launcher/` | pick game folder, settings, *Start* | planned |
| `patches/` | shadPS4-format XML sets | template present, compiler planned |

## Boot sequence (target)

1. `p2probe`/launcher resolves the game folder, refuses anything without
   `sce_sys/param.sfo` and a `CUSA00743` title id.
2. The prepared image (`work/game_image.bin`, built by `scripts/prepare.py`) is
   mapped at its link addresses in one reserved arena (see MEMORY.md).
3. The runtime installs its module table: the game's imports are resolved by NID
   to the C functions in `src/runtime/modules/`.
4. `libc.prx` and `libSceFios2.prx` from `sce_module/` are handled one of two
   ways — linked as native code (what bbport does) or reimplemented. This is an
   open decision; see MODULES.md, "The two PRX modules".
5. Control transfers to the ELF entry point. The game initialises the PopCap
   *Sexy* framework, opens `/app0/game_data/main.rsb`, creates a GNM context.
6. `libSceVideoOut` gives it a swapchain; `libSceGnmDriver` hands command buffers
   to `gpu/`, which records Vulkan work.

## What Peggle 2 actually is (measured, not assumed)

Strings in the executable show a PopCap *Sexy* engine build named `PeggleNext`,
compiled on a Windows build agent (`C:\BuildAgent\work\…\PeggleNext\…`), with
RakNet for its network transport (`PopNet/private/PopNetCore.cpp`) and Bink for
video (`bink/src/sdk/decode/binkdoframe.inl`). Concretely this means:

- **It is a 2D game.** No deferred renderer, no temporal effects, no per-object
  motion vectors. The graphics work is small triangles, textures and text.
- **It decodes video on the CPU.** Bink is in the game, not in a PS4 library:
  there is no `libSceVideodec` in the import list. That removes a whole
  subsystem bbport needed.
- **Its assets are one file.** `/app0/game_data/main.rsb` is a 2.15 GiB PopCap RSB
  (resource bundle) version 4. The runtime serves it as a large random-access
  file; the game's own `ResourceManager` does the rest (GAME_FILES.md).
- **C++ with RTTI.** Type names such as `N4Sexy8TimelineI8FeverGunEE` survive in
  the binary, which makes hooking and RE practical without a symbol server.
- **Its audio is Wwise over the platform output.** The binary carries Wwise's
  driver (`N4Sexy27WwiseInteractiveAudioDriverE`, `N4Sexy14WwiseSoundBankE`) and
  Wwise's thread names (`?AK::IOThread`, `AK::BankManager`, `AK::EventManager`),
  with `AK::LibAudioOut` as the backend name and `libSceAudioOut` in the import
  list. So `libSceAudioOut` must be a real output device; the decoding is Wwise's
  own code, not a PS4 library. `libSceAjm` is imported but no ATRAC9 string
  exists in the executable, so AJM use stays `unknown` (MODULES.md).

## What to expect on the way up (cross-version evidence)

The Xbox 360 port of the same game
([Peggle2Recomp](https://github.com/Tacitts/Peggle2Recomp), see REFERENCES.md)
records the title's boot order from its own run log. This binary has the same
engine and the same middleware (strings above), so that order is what the runtime
should expect as the modules come up:

| Step | 360 port's log | Evidence in this dump |
| --- | --- | --- |
| 1 | CRT init: critical sections, TLS, heap from the kernel | `libc`/`libScePosix` imports; the 2026-12-04 trace stops at the first `libc` allocation |
| 2 | Optional exports queried, "not found" handled | the import list carries `_stub_weak` variants for exactly this |
| 3 | Events, a worker thread, network startup | RakNet strings (`RakPeer.cpp`, `RakPeerInterface`) |
| 4 | Wwise threads plus the audio render client | `AK::IOThread`, `AK::BankManager`, `AK::EventManager`, `AK::LibAudioOut` |
| 5 | GPU: engines, ring buffer, interrupt callback, worker threads | `libSceGnmDriver`, `libSceVideoOut` |
| 6 | Profile sign-in, rich presence, network poll | `libSceUserService`, `libSceNpManager` |
| 7 | App object constructor starts RakNet | `CPopNet*` classes, `PopNet/private/PopNetCore.cpp` |

Two failure modes they documented are worth designing for rather than
rediscovering:

- **Network failure is fatal to the app object.** When `RakPeer::Startup` failed
  there, the app object was destroyed right after construction and later code
  used the dangling pointer. This runtime has to let RakNet bind a real socket
  (loopback is enough) instead of answering "no network".
- **Wwise's command queue needs a notification listener.** Without one its worker
  parks. Whatever shape `libSceAudioOut` and the event/listener calls take, they
  have to satisfy that wait, not merely return success.

## Design rules

- **One call at a time.** A module function is implemented when a call to it is
  observed, with its arguments and return value logged. `docs/MODULES.md` records
  the evidence. Guessing a signature is how a port spends a month on a crash
  that a log line would have explained.
- **The runtime is C, with one documented C++ translation unit.** It is entered
  from game code through function pointers; no static initialisers, no C++ types
  in any interface. A consequence measured in (az): a libc export that exists to
  *throw* (`std::__throw_regex_error`) cannot be served by returning a value,
  because the guest's call site has no continuation. The exception mechanism of
  (ba) is the one exception to the C rule: `ehexcept_raise.cpp` throws, because a
  `throw` of a class with a vtable and a `std::string` member cannot be written in
  C, and `ehexcept.c` forwards the guest's imported C++ ABI to the host runtime
  and registers the guest's `.eh_frame` with the host unwinder. Guest exceptions
  therefore cross this boundary *as* C++ exceptions, which is the PS4 ABI — never
  as a returned value.
- **A GOT slot's symbol type decides how it is filled.** `STT_FUNC` slots get a
  call thunk; `STT_OBJECT` slots get the object's address from the HLE object
  table, and an unimplemented object keeps its thunk and is reported. Filling a
  data slot with a thunk is a loader bug that surfaces as a guest crash reading
  the thunk's bytes — the (ay)/(az) stop, see `docs/BOOTLOG.md` (az).
- **Thread-local state is written only after the host FS base is restored.** While
  guest code runs, FS points at the guest TCB, and glibc keeps its static TLS at
  *negative* offsets from the base — so a store to a `__thread` variable in that
  window lands inside guest memory. Measured in (dg): the store to
  `t_guest_thread_fs` put the TCB address at guest stack `0x207fff58`, which held
  the return address `_init` had just pushed, and the guest resumed at
  `0x20800000`. `p2_import_call()` restores the host base first and records the
  guest's afterwards; nothing else may touch a thread-local before that.
- **The GNM-submission guest-call refusal is per thread.** A guest function called from inside a submission on the same thread has no guest thread context and must stay refused (`p2_guest_call_lock()`, `src/boot/boot.c:1088`); the flag is `__thread`, so a submission on one thread never refuses a legitimate guest callback (the `qsort` comparator) running on another thread (2026-12-16 (ph)).
- **Switching FS is syscall-free and needs no lookup.** `rdfsbase`/`wrfsbase`
  (FSGSBASE) do what `arch_prctl` used to, and `gettid` is gone because every TCB
  the runtime hands out comes from one pool at a fixed stride:
  Each TCB owns a 64 KiB **TLS pad** directly below it (`P2_TCB_PAD`, 2026-12-06 (dl)): glibc's
  static TLS block lives at negative offsets from the FS base, so any host TLS access made while
  FS holds a guest TCB writes at `TCB - offset`. With the TCB sitting on top of the guest stack
  those writes landed in guest frames (measured at guest stack `0x207ffc18`, a frame's saved
  canary). The pad is reserved for them and the guest's stack top is that far below the TCB; the
  guest itself has no `%fs:` reference in the whole image, so nothing legitimate uses it. A
  signal handler is entered with whatever FS the interrupted code had and restores the host's
  base partway through, so every handler is `P2_NO_STACK_PROTECTOR`: a canary read in the
  prologue would be compared against a different base in the epilogue.
  `p2_guest_fs_enter()` stores the thread's glibc TLS base at the TCB's index, and
  an import reads it back from that index. The instruction is probed once from
  `p2_boot_run()` (a temporary SIGILL handler around a real execution) because a
  CPU bit the kernel left disabled in CR4 faults instead of failing quietly; until
  the probe passes, the `arch_prctl` path is used. Two functions may return with
  the guest's FS in place (`p2_import_call`, `p2_guest_fs_enter`): GCC puts the
  stack-protector check after the switch, where `%fs:0x28` is the guest's guard,
  so both carry `P2_NO_STACK_PROTECTOR` and must not gain `%fs`-checked buffers.
- **The import boundary does no per-call symbol lookup.** A stub index names one
  RELA entry, one library, one NID and one export for the whole run, so `boot.c`
  resolves them once per index (`import_meta()`) and caches the export pointer and
  the `kMemoryExports` rule with them. Anything that formats a report resolves its
  own text when the report is written, not on the call path: that path serves
  millions of calls and makes no syscall at all (`docs/BOOTLOG.md` (dh): 2.5 M/s,
  up from 613 k/s before the caches and 1.10 M/s after them).
- **Guest memory keeps the guest's own address arithmetic.** A PS4 user pointer
  fits in 32 bits, so the engine stores GPU addresses by truncating the CPU
  pointer it holds; that is measurable in the dump (`docs/BOOTLOG.md` (dn): the
  submitted DCB address equals the direct-memory pool's low 32 bits plus an
  offset that stays 0x7dffe98 while the pool base moves). The runtime therefore
  resolves a submitted GPU address by asking the module that handed out the
  memory — the direct-memory pools (`p2_direct_resolve`) and the guest heap
  (`p2_heap_resolve_gpu`) — instead of assuming a fixed aperture base. If the
  host ever maps guest memory below 4 GiB the two become the identity and the
  resolvers keep working unchanged.
- **A submission is decoded where it is retired.** `gnm_retire` reads the DCB at
  its GPU address and walks the PM4 stream before the flip is presented, so a
  flip still completes only after its submission was read, and the packet counts
  the harness prints come from that same pass rather than a separate tool.
- **The renderer is behind one header.** `gpu/include/p2gpu.h` is the only
  interface the HLE modules use, so the runtime builds headless and the renderer
  can be swapped or stubbed in tests.
- **Nothing is copied from the game into the repository.** Not one byte: no
  disassembly dumps, no extracted textures, no `eboot.bin`. Tooling reads the
  user's dump at run time.

### What one presented frame's command buffer looks like (measured 2026-12-06)

Each flip submits two buffers (one per `sceGnmSubmitAndFlipCommandBuffers` call), 5,036-7,108 bytes
each. Layout of the first: `[0x000, 0x0bc)` is the block `sceGnmDrawInitDefaultHardwareState` is meant
to fill - zero here, because this runtime writes no default hardware state and says so - and the guest's
own packets start at `0x0bc`. They are `IT_SET_CONTEXT_REG` writes (colour-buffer base `0x318`, view
`0x31f`, `0x10`, `0x0f`, `0x02`, `0x05`, `0x2af`, `0x2d5`) and `IT_NOP`, ten packets in all, then a
run of zero dwords to `+0x1dc` and non-zero data after it. The second buffer of the pair carries the
frame's closing packet, opcode `0x88`, which this runtime reports as unknown. Across a whole run the mix
is NOP / WRITE_CONST_RAM / SET_CONTEXT_REG / 0x88 and **no draw or dispatch opcode**, which is why the
presented PNGs are uniform: the guest has not reached its draw stage.

### The command buffer is a slab with driver-reserved holes (measured 2026-12-06)

The guest does not hand over a dense stream: it reserves a fixed block for the driver's default
hardware state (188 bytes at the head, `sceGnmDrawInitDefaultHardwareState`'s) and a fixed block for
each shader bind (160 bytes for a PS bind, 116 for VS), and jumps over them. This runtime used to leave
those blocks zero and stop decoding at the first zero dword, which hid the whole frame. Two decisions
follow, both now in the code: the shader setters emit their real bind packets into the reserved space
(so a hole is only as large as the alignment padding, 4-32 bytes), and the walker reports a zero block
and resumes at the next non-zero dword instead of ending the buffer there. A submitted DCB therefore
decodes to ~400-480 packets, of which 8 are `IT_DRAW_INDEX_AUTO` draws.

## Performance floor and shader precompilation (kn)

The port is not "playable" if it stutters. Two hard requirements shape the GPU design and are part
of every phase's exit criteria (`docs/ROADMAP.md`):

- **60 fps at 1080p on the floor hardware** — Vulkan 1.2, 6 GB VRAM and 5 GB system RAM (the GTX
  1080 Ti and the Steam Deck are the reference machines). The flip rate the runtime already prints is the
  metric; a subsystem that cannot hold the floor is incomplete, not "optimised later".
- **All shaders compiled before the loading screen ends.** The GCN decode and the Vulkan backend
  build every pipeline the title/front-end path can reach during startup, then warm the pipeline
  cache. No presented frame may compile a shader or create a pipeline: a single frame that does is
  a stall bug. The precompile pass prints how many pipelines it built, and the cache is reused on
  later runs so the second boot is faster than the first.

Reference code is **copied, not rewritten**: where a checkout in `third_party/refs/` already
implements a behaviour (shadPS4's video core, GPCS4, opengnm, resogun-recomp, liborbis), the
vendored code keeps its licence header and the local deltas are recorded; a stable upstream
implementation replaces a local one, and the replacement is recorded in the pass's BOOTLOG entry.


## Modal dialogs are headless and complete (2026-12-07 (ko))

The PS4 common dialogs are system UI drawn above the title. This port has no such surface, so a
dialog is modelled as a state machine the guest polls: `sceCommonDialogInitialize` once per
process, `sceSaveDataDialogInitialize` per service, `Open` reading the mode from the parameter at
`+52`, a normal dialog completing immediately with button OK while a progress bar (mode 5) stays
running until `Close`, `UpdateStatus` reporting the status without advancing it, and
`GetResult` refusing with `NOT_FINISHED` until the dialog is finished. That is the behaviour two
emulators and a recompilation implement (resogun-recomp `src/runtime_services.c:265-315`,
ChonkyStation4 `SceSaveDataDialog.cpp`, shadPS4 `savedatadialog.cpp`), and it is what the guest's
frame tail tests for (`UpdateStatus == 3`). It is a decision, not a shortcut: a title that expects
the user to accept a save dialog sees the accept path; nothing is faked with a silent zero, and
the statuses/errors are the API's own values.


## Player window mode (qh, 2026-12-18)

`p2boot --play` runs the guest in a real SDL3 window whose Vulkan swapchain receives each flip's
translated target directly (`P2_GPU_BACKEND=1`, `P2_GPU_COMPOSE=0`, `P2_GPU_WINDOW=1`). The CPU
software compositor, the scanout-buffer copy, the message-dialog overlay and the frame dump are
off in this mode; `sceVideoOutSubmitFlip` presents the named target on the swapchain and exits 0
when the user closes the window. Without `--timeout` there is no alarm. The headless runs keep
the previous readback/soft-compose path. SDL3 is therefore used for both `libScePad` input and
the player window; rendering and presentation remain Vulkan.
