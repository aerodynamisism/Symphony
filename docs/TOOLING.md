# Tooling

Three tools, one per question a debugging session starts with. They are built
against what this project has: a headless runtime (`p2boot` prints everything it
measured) and a source checkout of shadPS4 in `third_party/refs/shadPS4/`.

| Question | Tool |
| --- | --- |
| Did this change regress the run? | `scripts/headless_probe.sh` |
| What does the run actually report? | `tools/emu_debug.py` |
| What does the original do in an emulator? | `scripts/reference_probe.sh` |
| Which references exist, so the sweep can run? | `scripts/fetch_refs.py` (also called by `tools/ref_search.py`) |

Everything here obeys the project rules: `tools/` only reads, `scripts/` writes
under `out/`, game data stays in the user's dump, and no tool downloads or
decrypts game content.

## `scripts/fetch_refs.py` — provision the reference checkouts

`third_party/refs/` is git-ignored, so a fresh clone of this repository has none
of the twenty reference trees, and the mandatory sweep cannot run. This script
clones exactly the checkouts `docs/REFERENCES.md` lists, shallow, into
`third_party/refs/<name>`, and never touches one that is already there.

```bash
python3 scripts/fetch_refs.py            # clone what is missing
python3 scripts/fetch_refs.py --check    # what is missing, clone nothing
python3 scripts/fetch_refs.py --only shadPS4 Kyty
```

`tools/ref_search.py` runs it automatically when the directory is missing or
empty, so a sweep on a fresh clone provisions its references first; `--no-fetch`
keeps the search strictly read-only. A failed clone stops the sweep with the
git error instead of reporting an empty sweep as "not covered by anything".
Both records — the sweep and the reference-emulator comparison — are checked by
`ctest` case `pass_commit` (see [AGENTS.md](../AGENTS.md), "Every pass").

## `scripts/headless_probe.sh` — regression gate

Runs the guest with no window for a fixed budget and grades the run against the
invariants every healthy run has printed since `docs/BOOTLOG.md` (la)/(lb).

```bash
scripts/headless_probe.sh --seconds 20                    # plain run
scripts/headless_probe.sh --seconds 20 --audio            # require the ALSA sink
scripts/headless_probe.sh --seconds 12 --frames 3         # dump 3 frames to out/frames/current
scripts/headless_probe.sh --seconds 20 --env P2_TRACE_IMPORT=scePad
```

A budget under 10 seconds is refused (exit 2): the guest presents nothing before
that, so the probe would report a healthy run as a regression. Measured: an
8-second run prints `flips=0.0/s buffers=0 draws=0`.

It fails (exit 1, details on stderr) when the process does not end at its own
timeout with status 0, when a fault or unrecoverable line appears, when the flip
rate falls under `--min-flips` (default 50), when draws fall under `--min-draws`,
when the HLE export census shrinks below 250, or — with `--audio` — when the
device does not open, accepts no frames, reports a failed write or does not drain
cleanly. Exit 2 is a usage or prerequisite error (no build, no dump).

`--frames N` sets `P2_FRAME_DUMP=N` **and** `P2_FRAME_DUMP_ALL=1` on purpose:
nothing on this port composes a frame yet, and the present path only dumps a flip
after a composition, so without the second flag `--frames` would silently write
nothing. The frames it writes are the buffer as the guest left it, which is the
only thing there is to grade today.

Budget matters for the numbers: 20-second runs are the ones the recorded
56.8-59.4 flips/s band refers to. A 12-second run divides by a shorter presenting
span and reads 57.9-59.9 in the measurements above, so compare like with like.

## `tools/emu_debug.py` — what the run reported

Reads a run log and prints the stop, the metrics, the traced imports, the ones
answered 0, and the HLE lines. No guest is started.

```bash
python3 tools/emu_debug.py out/logs/headless.log
python3 tools/emu_debug.py out/logs/x.log --imports 15 --json
python3 tools/emu_debug.py --compare out/logs/a.log out/logs/b.log
```

`--compare` prints the raw metrics and then the **per-command-buffer** invariant
(draws, packets, HLE calls, answered-0 per buffer) plus the flip rate, and only
counts a difference as drift when one of those moves by more than 10%. That is
what makes a 12-second run comparable with a 20-second one: the totals differ by
design, the work per buffer must not.

## Frame folders — `out/frames`

Every frame picture lives under `out/frames`, in three folders and nothing else. Everything a run
writes that is not a picture — logs, the shader, DCB, xform and atlas dumps, the prepared image and
the reference emulator build — goes to `work/`, so `out/` holds pictures only:

| Folder | Holds |
| --- | --- |
| `reference/` | the emulator capture the port is graded against (240 frames of the title screen); its logs and XDG data live in `work/reference-capture/` |
| `current/` | the port's own frames, written by `P2_FRAME_DUMP`; cleared at the start of each probe |
| `oldframes/` | every earlier capture and test dump, one folder per run name, kept for comparison and never graded. A new probe moves the frames of the pass before it here as `<run name>-<time>/`, so a capture is kept and a fresh run is still graded on its own frames only |

Grading reads the other two by name, so no run has to change a default:

```bash
python3 tools/frame_compare.py out/frames/current --against out/frames/reference
```

## `scripts/reference_probe.sh` — what the original does

Runs the original game in shadPS4 on a private virtual display, captures what the
emulator presented, grades it the way the port's own frames are graded (distinct
colours quantised to 5 bits per channel, how much is lit), and prints the port's
frames from `out/frames/current` beside it.

```bash
scripts/headless_probe.sh --seconds 20 --frames 8   # port side
scripts/reference_probe.sh --seconds 60              # emulator side, same grading
```

Discovery is explicit, never invented:

* the emulator binary is `--shadps4 PATH`, `$SHADPS4_BIN`, a build of this
  project's checkout (`out/shadps4-build/shadps4`, `third_party/refs/shadPS4/
  build*/shadps4`), or `shadps4` on `PATH`; `--build` fetches the checkout's
  submodules, applies `tools/shadps4-softvk.patch` and compiles it;
* a display is Xvfb started on a free `:N`, or `--display :N`; with neither the
  probe exits 2 instead of opening a window on the desktop;
* the Vulkan driver is `--icd FILE`, `$VK_ICD_FILENAMES`, a provisioned lavapipe
  ICD, or the system default;
* frames come from `ffmpeg`'s `x11grab` on that virtual screen, so what is graded
  is what the emulator actually presented.

### Working configuration on this machine (measured, 2026-12-08)

shadPS4 is built from `third_party/refs/shadPS4` (the only shadPS4 on this
machine: no binary or AppImage survives) — clang 23.1.5, Ninja, Release,
`-DENABLE_SYSTEM_LIBRARIES=OFF` so its vendored Boost/pugixml/toml11/x86 libs are
used, since none of them is installed and sudo is not available. All 45 top-level
submodules plus the nested ones (sirit's SPIRV-Headers, toml11's docs/tests) must
be checked out or CMake stops with `add_subdirectory given source ... which is not
a existing directory`.

| Requirement | What is used | Evidence |
| --- | --- | --- |
| Vulkan | Mesa lavapipe (`lvp_icd_abs.json`) from a local reference cache | `GPU memory budget is 6076 MiB`, `apiVersion 1.4.363` |
| Display | Xvfb from the same cache, started on a free `:99`-`:130` | `private Xvfb on :100` |
| Windowing | `SDL_VIDEODRIVER=x11` | shadPS4 creates a real SDL window; without this SDL picks Wayland and dies with `the video driver did not add any displays` |
| Config | a private `XDG_DATA_HOME` under `out/ref-<name>/xdg`, seeded from `~/.local/share/shadPS4` | a brand-new config writes its log asynchronously, so a 30 s run looks hung with one printed line |

One **local change to the emulator build** is required, and it is recorded as a
patch (`tools/shadps4-softvk.patch`, 2 files) rather than hand-applied. shadPS4's
buffer arenas are sparse buffers of `ARENA_PAGE_BITS = 32` bytes, i.e. 4 GiB each.
This host's software Vulkan reports `maxBufferSize = 4095 MiB`, so the second
arena's `vkCreateBuffer` returned `VK_ERROR_OUT_OF_DEVICE_MEMORY` and the renderer
asserted (`vk_platform.h` `Check`) before it drew anything; the backtrace runs
`BufferCache::GetArena` → `Buffer::Buffer` → `UniqueBuffer::Create`. The fix is
the one resogun-recomp already uses
(`gpu/shadps4/video_core/buffer_cache/buffer_cache.cpp:67`): shrink the arena page
until two pages fit the driver's limit. Measured after the change:
`Buffer arenas of 1024 MiB (driver buffer limit 4095 MiB)` and no OOM.

Measured invocation and result (no manual path fixing):

```bash
scripts/reference_probe.sh --seconds 80 --name peggle2
# 160 frames captured, 154 with content, best 1442 distinct colours, median 1353, lit 100.0 %
# rc=124 (still running at the budget), crash_lines=0
# DIFF vs out/frames/current: median_colours +1352, colour_ratio 0.001, median_lit +100.0 pp
```

That asymmetry is the honest reading: the original renders Peggle 2's title
screen in the emulator (frame 80 of the run is the Peggle 2 logo, the PLAY button
and the 2014 EA notice), while the port's own flip buffer is still clears only, so
the comparison currently measures *how far* the port is from a real frame rather
than a small pixel delta. Only 154 of 160 captured frames have content because the
first frames are the Xvfb root window before shadPS4 maps its window.

shadPS4 has no GDB stub in this checkout (`grep -r gdb src/` finds only fonts and
unrelated code), so there is no emulator-side register/memory probe to mirror
here. This runtime does that job from inside the guest instead, through the
`P2_*` probes documented in `docs/ENVIRONMENT.md`.

Limits that remain: lavapipe is a software rasteriser on a 2-core host, so the
reference run needs ~15 s of budget per presented second and the flip rate inside
the emulator is not comparable to the port's 60 fps target; and the comparison is
frame-set to frame-set (median over each side), not per-frame aligned, because the
two runs do not share a clock or a scene position.

## `P2_GPU_COMPOSE` — the guest's own draw path in a normal run

The composition stage is **on by default** (`P2_GPU_COMPOSE=0` turns it off; the per-second work is
bounded by `P2_GPU_COMPOSE_BUDGET_MS`, default 120 ms). Before it existed, `xform_track` and
`xform_draw` both returned unless `P2_GPU_XFORM`, `P2_GPU_PASSES`, `P2_GPU_SHADE` or `P2_GPU_RASTER` was
set, so a normal run decoded every draw packet and executed none: the flip buffer could only hold the
clear. With it on, the register image (`CB_COLOR0_BASE`, the `T#` at `SH 0x10`) is kept and each draw is
offered to `compose_try`, which executes the guest's own full-surface copy as a row copy when the
destination is a registered scanout buffer or a surface the present copy samples.

```bash
./build/src/p2boot Game/CUSA00743 --timeout 120                       # composition on, counted
P2_GPU_COMPOSE_BUDGET_MS=200 ./build/src/p2boot Game/CUSA00743 --timeout 60   # more per second
P2_GPU_COMPOSE=0 ./build/src/p2boot Game/CUSA00743 --timeout 60       # instrument-only behaviour
```

It prints two kinds of line, both bounded: the first six draws' gate inputs
(`CB 0x... -> buffer N, present source N, T# at SH 0x10 ...`), and a running summary every 200,000 draws
(`N draw(s): X naming a registered buffer, Y naming a known present source, Z copied, ...`). Measured
120 s run with the stage on: 780,000 draws, 772,222 naming a known present source, **13,647 copied**,
120.2 ms spent, **59.5 flips/s** — the presenting path does not regress.

What it currently cannot do is measured in `docs/BOOTLOG.md` (le): the present surface is filled by draws
sampling a 4096x4096 BC3 atlas (`dfmt 37`) through a UV sub-rect, which an identity copy cannot express,
so 360,217 draws in that run were refused and `out/frames/current` stayed clears. `xf_texel` already decodes BC3
(case 37); the missing piece is a UV sampling blit, not a decoder.

### The sampling blit inside `P2_GPU_COMPOSE`

A draw whose source does not match its target 1:1 is executed by `compose_blit()`: it reads the
draw's own T# (`xf_image_decode`: base, data format, dims, tiling index), takes the UV rect from the
draw's own vertex attribute (first attribute whose two leading channels are in [0,1] on every vertex
and differ between them), and writes the rect into the surface `CB_COLOR0_BASE` names — a row copy
when the rect is the target's size, nearest-sample otherwise. Each texture is decoded **once** into a
cached RGBA surface (`P2_ATLAS_MAX` = 4); the guest's tiling index is tried first, then linear and
Display2DThin, and the variant holding content is kept and printed. BC3 (`data_format 37`) and
`8_8_8_8` (10) are covered.

```bash
P2_GPU_COMPOSE_OFFSCREEN=1 ./build/src/p2boot Game/CUSA00743 --timeout 60   # follow offscreen targets too
```

Offscreen targets are off by default because following every one of them costs the presenting path
(measured 52.4 flips/s vs 57.9) and, in this build, has nothing to sample: the guest never uploads the
textures its draws name. The evidence and the numbers are in `docs/BOOTLOG.md` (lf). A surface that
holds no pixels is never copied (an 8.3 MB `memcpy` for an all-zero source cost 12 of 55 flips/s), and
each refusal is reported once:

```
[compose] the surface 0x6001f9bf8000 named by draw #8 holds no pixels yet; not copied
[compose] decoded the guest's 4096x4096 texture at 0x1e6138000 once (data_format 37, tiling 13,
          0 non-black sample(s)): 16777216 texel(s) in 1765.9 ms
```

## Answering "does the guest's load actually run?" — the (lg) probes

Three switches were added for that question, all off by default:

```bash
P2_IMPORT_TRACE=ScePad ./build/src/p2boot Game/CUSA00743 --timeout 5    # every import of that library
P2_IMPORT_SUMMARY=1 ./build/src/p2boot Game/CUSA00743 --timeout 20      # which exports answered 0, by count
P2_PAD_SCRIPT="3000:4000,3400:0" ./build/src/p2boot Game/CUSA00743 --timeout 20   # scripted buttons
P2_RSB_TRACE=1 ./build/src/p2boot Game/CUSA00743 --timeout 25           # every read on main.rsb
```

- `P2_IMPORT_TRACE=<substring>` prints `[import] <lib> <nid> (<nid text>) implemented|MISSING` for every
  import the guest names in a matching library, then a summary line. It reads the guest's own import
  table, so a missing entry is evidence rather than a guess.
- `P2_IMPORT_SUMMARY=1` prints `unimplemented N call(s): <lib> NID <nid>, first from guest <addr>` per
  entry that answered 0, which is how `recvfrom` (11,301 calls) and `sceAjmBatchErrorDump` (249) were
  identified in (lg) from `third_party/refs/fpPS4/ps4libdoc.pas`.
- `P2_PAD_SCRIPT="ms:mask,ms:mask,..."` overlays button bits on the pad data from the first guest pad
  read (Cross = `0x4000`, Options = `0x8`), logging each change. A press that no guest read has
  reported yet is *held* until one does, because the guest polls the pad at ~40 reads/s while it loads
  and then only every few seconds: a 400 ms step between two polls used to vanish, and (kk) measured
  four such steps reading 0 button-mask changes. `scePadReadState` logs the first guest
  reads and every button change it sees, so "input was delivered" and "the guest never asked" are told
  apart: in (lg) the scripted run produced no guest read line at all — the guest calls `scePadInit` and
  never `scePadOpen`.
- Semaphore waits and posts are attributed (`[sync] sem slot N: first wait/post by host tid T, guest
  caller 0x...`), which names the thread behind a `NEVER POSTED` object: in (lg) those were the idle
  `BinkAsy1..4` video workers, not the load.

## Reading the guest's own code, and the app-state byte

The guest is native x86-64, so its logic can be read instead of guessed. Extract the first PT_LOAD
through the dump's own SELF entry table and disassemble it at its mapped address:

```bash
python3 - <<'PY'
import sys, pathlib
sys.path.insert(0, 'tools'); import gameinfo as g
eboot = pathlib.Path('Game/CUSA00743/eboot.bin')
si, off = g.read_self(eboot); elf = g.read_elf(eboot, off)
seg = g.segment_sources(si, elf)[0]
data = eboot.read_bytes()
open('out/disasm/load0.bin', 'wb').write(data[seg['container_offset']:seg['container_offset']+seg['file_size']])
PY
**Image-relative versus absolute guest addresses.** A fault or backtrace line prints both forms,
for example `0x4019b141 (guest 0x19b141 (LOAD 0 rx))`. The second is **image-relative**: add the image
base `0x40000000` before looking it up, otherwise `0x19b141` looks like code in a separate low-loaded
module that does not exist (pass (bd) lost a pass to that). The same rule applies to
`P2_CODE_COUNT`, whose argument is an offset (`2fb020` for `0x402fb020`), and to `P2_BREAK_GUEST`,
which accepts either the offset (`351c0d`) or the biased guest address (`0x40351c0d`); the base is
added exactly once. `tools/disasm_range.py` takes absolute addresses
because it disassembles with `--adjust-vma=0x40000000`.

objdump -D -b binary -m i386:x86-64 --adjust-vma=0x40000000 \
        --start-address=0x4039df20 --stop-address=0x4039dfa0 out/disasm/load0.bin
```

That is how `docs/BOOTLOG.md` (lh) reads the app driver's state machine: `sceSystemServiceGetStatus`'s byte
+5 (`is_in_background_execution`) selects state 3 vs 1, the driver only calls the virtual
`AppStateChanged(0x4017a180)` when that differs from `app->state`, and `AppStateChanged(1)` is the only
path to the producer slot `+0x30` that writes the poster. The runtime reports byte +5 as background for
the first 400 ms and foreground afterwards, so the guest takes the same 1 -> 3 -> 1 transition pair a
console produces behind its splash.

```bash
P2_GPU_STATE_TOGGLE=150 ./build/src/p2boot Game/CUSA00743 --timeout 45   # alternate the byte, to prove the callback fires
```

The first six `GetStatus` reads are logged (`[hle] sceSystemServiceGetStatus #N -> +5=… (… ms)`).

## Following the resource loader: `P2_TRACE_LOADER` and `P2_FIOS_TOTAL`

Peggle 2 loads everything from `/app0/game_data/main.rsb` (2,313,433,088 bytes). The load sequence is
visible from the runtime side without patching guest code:

```bash
P2_TRACE_LOADER=1 ./build/src/p2boot Game/CUSA00743 --timeout 40   # the 400 import calls after the first sceFiosFHOpen
P2_FIOS_TOTAL=1   ./build/src/p2boot Game/CUSA00743 --timeout 60   # cumulative bytes the guest has read
```

`P2_TRACE_LOADER` arms on the first `libSceFios2.sceFiosFHOpen*` call and then prints every following
import call with four arguments and the guest return address; an import this runtime does not implement is
printed with its NID and base64 name instead of a name, which is how a missing export is identified from
the guest's own call rather than from a list. `P2_FIOS_TOTAL` counts every byte `sceFiosFHRead*` returned
and reports it every 64 reads.

Measured with both: the guest opens the bundle, reads it in `0x40000`-byte sync chunks through
`sceFiosFHReadSync` from guest `0x623ce8` (with `sceFiosFHRead`/`sceFiosOpIsDone` used for the first
`0x800`-byte header probe), reaches **448 reads / 0x7032000 bytes (5.1 %)** and then issues no further
read for the rest of the run — six minutes inclusive. At that point the thread dump shows every thread
parked in `sceKernelWaitEqueue`, `sceKernelWaitEventFlag`, `sem_wait` or a `pthread_cond_wait`, so the
stall is a wait, not slowness.

The same run's vertex tally explains why nothing can appear on screen even once content exists:

```
[tally] after 784000 draw(s) (784000 tallied, 0 with no vertex fetch): 2 attribute table(s):
        fb9f8000 fa3f0000; colour dwords at +16: ff000000 x784000; first vertex: (0.000,0.000) x784000
```

Every draw the guest submits carries vertices at the origin, so no rasteriser can cover a pixel for it.
Compare that line before drawing any conclusion from texture or atlas counter.

## Reading a blockaded thread: `P2_SYNC_TRACE` and `P2_THREAD_TRACE`

Two probes answer "why did this thread stop?" without patching guest code:

```bash
P2_SYNC_TRACE=1 ./build/src/p2boot Game/CUSA00743 --timeout 40        # first wait and signal per condition variable
P2_THREAD_TRACE=<host tid> ./build/src/p2boot Game/CUSA00743 --timeout 40   # every import call made by one thread
```

`P2_SYNC_TRACE` prints each condition variable's first wait and first signal with the guest caller and
whether the object exists in the runtime's table; a wait with no matching signal on the same address is the
shape of "parked forever", and a wait on an unknown object is the shape of "the guest used a static
initialiser". `P2_THREAD_TRACE` follows one host thread (get its tid from `P2_FIOS_TOTAL`'s report or from
the harness's thread dump) and prints its import calls, which is how a blockaded thread's last call is read
back; a thread that makes no HLE call at all is spinning in guest code.

Measured on the resource-loader stall: ground truth is that the reader threads are two, that the reads are
`P2_RSB_TRACE`-visible exact reads through the helper at guest `0x40623c60` (`fseek` then `fread`, result 1
only on an exact count), and that the only condition variable waited on in a whole run is signalled by
guest `0x69f7c5` and `0x8ca80b`. Use the vertex `[xform] desc[k]` dump before trusting the `[tally]`
"first vertex" line: for a quad the first vertex is its first corner `(0,0)`, which looks degenerate and is
not.

## Seeing where the guest's threads actually are: `P2_PROFILE` and `P2_WATCH_NID`

The guest runs natively, so a thread parked in guest code shows up in the harness's thread dump with no HLE
frame and no address that means anything. Two probes close that gap:

```bash
P2_PROFILE=1 ./build/src/p2boot Game/CUSA00743 --timeout 40          # 5 ms SIGPROF sampling, RIP -> guest address
P2_WATCH_NID=0xC4FE397889ED122B,0x2A5FD36EB0D4F583 ./build/src/p2boot Game/CUSA00743 --timeout 40
```

`P2_PROFILE` samples with `ITIMER_PROF`/`SIGPROF`, maps RIP back into the guest image and prints the hottest
guest addresses with the running sample total every five seconds: a growing total with one dominant address
is a spin, a total that stops growing is an idle process, and the addresses tell you which guest function to
disassemble next. `P2_WATCH_NID` prints every call to the listed NIDs without the import log's budget, so
"this export is never called" is a measurement rather than an absence.

Measured with them: the guest's decompressor (`0x406192b0` byte-copy loop, `0x406192e0` bit reader over an
8-byte-stride table) is the hot code during the load phase, and the total sample count stops growing
afterwards — the guest goes idle while presenting continues. `P2_WATCH_NID` shows `recvfrom` called 34,209
times and the two missing `libSceFios2` exports (`sceFiosFHStatSync`, `sceFiosFHWriteSync`) never called, so
implementing those two would change nothing; record such a result instead of implementing blind.

### Per-thread attribution, and the last call of a blocked thread

A global "hottest address" list cannot say *which* thread a stall belongs to, and a thread that is parked
inside an HLE call takes no samples at all. Two additions close both gaps:

- `P2_PROFILE` prints `[prof] tid <tid>: <n> sample(s) at guest 0x...` — the last address that thread
  sampled twice in a row, so a spin shows a high count and an idle thread shows one or none.
- It also prints `[prof] tid <tid>: last import call <lib>.<name> from guest 0x...` for every thread, and
  the newest of those two lines wins: that is the primitive a blocked thread parked in.
- `P2_THREAD_TRACE=decomp` resolves the decompressor thread from its samples (any sample in
  `0x619000`-`0x61a000` from the image base) instead of needing its tid in advance.
- `P2_WATCH_NID` lines now carry an elapsed-ms field, so two NIDs can be compared in time as well as in
  address (849 signals to one cond object against 225 timedwaits on it was read that way).

Reading it produced the (ll) entry: the reader thread's last call is `pthread_cond_timedwait` from guest
`0x624bbe` (the decompression worker's own queue at `0x40624b40`), its last sample is a hash-chain walk at
`0x406b1b40`, and the only threads that never run at all are the four `sem_wait` workers at `0x907e29`.

### The read path: requested vs returned, and the tail

`[rsb]` now prints `got` as well as the requested size, because a short read is the difference between "the
archive ends" and "the guest stopped asking", and the totals print past 100 MB in addition to the 64-read
cadence — that cadence is exactly how a 322,140,160-byte load had been recorded as 117,538,816 bytes.
`P2_FIOS_READ_BT=n` walks the guest frame-pointer chain for the first n reads and for the first few reads
past 288 MB, which names the loader function that issued the last read instead of inferring it:

```bash
P2_FIOS_READ_BT=1 P2_FIOS_TOTAL=1 ./build/src/p2boot Game/CUSA00743 --timeout 24
# [fios] bt read #486 at 0x1331f000 byte(s), rbp 0x7f1884541b60:
# [fios]   frame 1 rbp ... return 0x4069bed8      <- the synchronous read worker
# [fios]   frame 3 rbp ... return 0x4069f5c9      <- the thread that also cond-waits at 0x69f5eb
```

## Reading a guest routine out of the image: `tools/disasm_range.py`

The 12 MB image disassembles to a 113 MB text file once; after that a routine is a window, not a process:

```bash
python3 scripts/prepare.py CUSA00743            # writes out/disasm/load0.bin (and load0.txt on demand)
python3 tools/disasm_range.py 0x40300e80 0x140  # start, length
python3 tools/disasm_range.py 0x402fb300 0x80   # start, end
python3 tools/disasm_range.py 0x40303a50 0x900 -g '0x19\(%r'   # only matching instructions, with context
```

It is read-only and standard library only, and it is how this pass read the producer, the `+0x19` setter and
clearer, the poster vtable's methods and the Bink worker body. The addresses come from traces
(`[probe] poster object vtable`, `[sync] sem frame`, `P2_PROFILE`), so the loop is: trace an address, disassemble
around it, then trace the operand it tests.

### Two probes for "is this flag ever set" and "who is waiting here"

- `P2_POSTER_POLL=1` samples the poster object's `+0x19` on **every** `sceSystemServiceGetStatus` call
  (~600/s) and prints cumulative counts every 2,000 reads:
  `[poster] +0x19 sampled 6000 time(s), non-zero 0 time(s), max 0`. A once-per-five-seconds sample cannot tell
  "never set" from "not set right now"; this can, because the byte is set at handler entry (`0x402fb30d`) and
  cleared at the owner's exit (`0x402fa70a`).
- `P2_SEM_BT=1` prints the guest frame chain at the first wait on each semaphore, which is what names the
  worker behind a parked `sem_wait` (the immediate caller is always the guest's libc at `0x907e29`).

### Two vtables, and a probe for an allocation that would never otherwise be visible

`[probe] poster object vtable` now dumps **96** entries of the primary vtable and 40 of the secondary
(`[probe] poster secondary vtable`, taken from `[obj+8]`), because a slot number alone is ambiguous: in
`0x40c2fd70` slot `+0x58` is the make-screen body `0x402fa700`, while in `0x40c2fdf0` the same `+0x58` is the
RTTI helper `0x4080b4f0`. Reading a dispatch site as "slot +0x58" without knowing which vtable it came from is
how a live helper gets mistaken for a dead entry point.

When a function has no caller, the way to prove it never runs is its first observable side effect. `0x402fa700`
allocates 0x40 bytes at `0x402fa724`, so the `operator new` hook carries:

```
[probe] make-screen 0x402fa700 ran: operator new(0x40) from 0x402fa724
```

The line never appears in a run, which is the runtime half of "no instruction in the image calls this entry
point". The same technique measured the poster's `+0x19` flag (`P2_POSTER_POLL`, 0 of 6,000).

### (lnm) Counting the draw stream: `P2_GPU_SCAN` and `P2_FLIP_CALLER`

`P2_GPU_SCAN=1` prints one line per **distinct pixel program**: its address, the draw it first appeared at,
whether it samples (`sample 0/1`), the sampled T# base, width, height and data format, plus the shader's
user-data words. Two lines in a 55 s run means the engine submitted two pixel programs in total, which is how
"the scene renderer never runs" was established rather than inferred. Use it before any texel theory: if no
program samples a material texture, the flip cannot contain texels no matter what the blit does.

`P2_FLIP_CALLER=1` prints the guest return address behind every present, from inside the single function all
three present entry points funnel through (`sceVideoOutSubmitFlip`, `sceGnmSubmitAndFlipCommandBuffers`,
`sceGnmRequestFlipAndSubmitDone`). Probing the individual entry points is not enough: this guest presents
through `sceGnmSubmitAndFlipCommandBuffers`, and lines printed from inside it interleave with other threads'
stderr, so anchor the probe at the common function and at its first/last flips only.

`P2_PROFILE=1` also prints a per-thread `[prof] tid N: streak at guest 0x...` line, which is how the LZ copy
loop at `0x406192b2` was attributed to the decompression thread rather than the render thread.

### (lnn) Naming the frame's passes, and the sign-in event's poll rate

`P2_GPU_PASSES=1 P2_GPU_PASSES_FRAMES=n` prints a frame as an ordered pass list: each group's draw
count, its render target (with the present surface called out), the vertex buffer, the sampled T#, the
vertex count and the xform scale/translate. That is what turned "the surface is never written" into
"the guest writes it twice per frame with black fills": the target of each draw and the T# each draw
samples are on the same line, so a scene-to-post chain is readable at a glance
(`0x01f9bf80 -> 0x01f88900 -> present`).

`P2_USER_POLL=1` prints how often `sceUserServiceGetEvent` is polled and from which guest address, on
the empty path. It is how the sign-in event was shown to be consumed but not to gate anything: the
poll rate is identical before and after the event is delivered (1200+ calls in 20 s, always from guest
`0x39eb69`). Use it before attributing a black screen to a missing service event.

## Ghidra — reading the guest's own decisions

The port's answers have to come from what the guest does, and the guest's code is the last word on
questions a trace only narrows down ("which pixel program is bound to this draw", "what builds this
uniform"). Ghidra reads that code. Three pieces, all in this repository:

| Piece | What it does |
| --- | --- |
| `tools/self2elf.py` | unwraps `eboot.bin` (a SELF) into a plain ELF64 Ghidra can import |
| `scripts/ghidra.sh` | `setup`, `import`, `decompile`, `run` |
| `tools/ghidra/DecompileAt.java` | postScript: decompile the function around a guest address, name its callers |

```bash
scripts/ghidra.sh setup                  # fetch and unpack Ghidra under third_party/ghidra (ignored)
scripts/ghidra.sh import                 # build analysis/eboot.elf and analysis/ghidra/eboot.gpr
scripts/ghidra.sh decompile 0x3a1ccd     # the function that contains that guest address
scripts/ghidra.sh run DecompileAt.java 0x3a1ccd 0x3a888889
scripts/ghidra.sh findstring "Gnm::submitDone"   # strings, with the function each one sits in
```

`findstring` is the fast way in: an error or format string usually sits in the function that builds
the thing you are chasing. Measured on this image: `findstring Gnm` reports
`0096b14f (no function) "?Gnm::deleteEqEvent failed: 0x%08X"`, `0096b231 ... "Gnm::addEqEvent
failed: 0x%08X"`, `0096b492` and `00972198 ... "Gnm::submitDone failed: 0x%08X"`, and
`0097cbf0 ... "C:\\Program Files (x86)\\SCE\\ORBIS SDKs\\1.700\\target\\src\\gnmx\\gfxcontext.cpp"`
— the guest's own SCE GNMX strings, in the clear.

### Nothing here is decrypted, because nothing is encrypted

The dump's `eboot.bin` is a SELF, but its segments are plaintext: this is what a decrypted-PKG tool
leaves behind, which is why the port runs it (`src/loader/self.h`). Measured on the container: header
`4f153d1d`, version 0, mode 1, endian 1, `key_type 0x101`, `header_len 1024`, `meta_len 976`, and
eight entries whose properties are `0x110004`, `0x002804`, `0x310004`, `0x102804`, `0x510004`,
`0x702804`, `0x710004`, `0x802804` — the data-bearing ones are the `...2804` words (bit `0x800`), and
none sets bit `0x1`. The bytes at PT_LOAD 0's first offset are ASCII (`/libexec/ld-elf.`), and Ghidra
decompiles real x86-64 from the same image (`FUN_003a1c80`, 164 bytes). No key, no decryption step,
and no tooling here downloads or decrypts anything.

The unwrap follows the rules this repository already measured, not a second reading of the format:
`src/loader/self.c` `p2_self_read()` for the 32-byte container header and its 32-byte entries, and
`src/boot/boot.c` `segment_container_offset()` for which program header an entry describes
(`(props >> 20) & 0xfff == index`, data-bearing when `props & 0x800`, file size equal). The image
keeps PT_LOAD 0 at guest address 0, so **a guest virtual address is also the Ghidra address** and no
rebasing is needed: a `0x6001fb9f8000` style heap pointer has to be traced in the port's own logs,
but code addresses (`0x3a1ccd`, the `libc.memcpy` caller) resolve directly.

`analysis/eboot.elf` is ignored by git (`*.elf`) and rebuilt in seconds by `import`; the project
directory `analysis/ghidra/` is tracked, which the owner approved on 2026-12-11 (`AGENTS.md`, ground
rules). No key material is involved: the dumped eboot already carries plaintext segments, which is
why the guest runs at all.

Ghidra is a reading tool, not a source of truth about behaviour. A decompiled function says what the
guest's code is; the port's claim about a draw still has to come from the register dump of that draw.

## `tools/import_audit.py` — the import surface, against the image

```bash
python3 tools/import_audit.py CUSA00743            # counts, the wrong-NID list, every unbound import
python3 tools/import_audit.py CUSA00743 --json     # one object, for a report
```

The image is the authority, not a NID list: the tool reads the SAME SCE dynamic tags
`loader/dynlib.c` parses (import libraries, `DT_SCE_JMPREL`, the symbol table), takes the library
index from each symbol record's `#L` field and the NID from its base64 hash, and compares that set
with the `{library, NID, name}` rows in `src/runtime/modules/*.c`. Names come from fpPS4's
`ps4libdoc.pas` when `third_party/refs/` is present.

It reports two things a boot cannot:

* imports the runtime does not register — a boot only names the ones the guest actually calls;
* imports whose *name* is registered under a **different** NID. That comparison is what found five
  GNM exports registered one byte or one nibble off and the libc entry that served `_Stoul`'s NID
  while calling itself `strtol`; none of them could ever match, and a run says nothing because the
  call just answers 0.

Read-only and standard library only, like the rest of `tools/`. Measured on this dump: 514 imports,
286 registered, 228 unbound (2026-12-08, (lno)).

### `P2_BREAK_GUEST` line fields (bz)

Every hit prints the object it names (`rdi`, its vtable, `rdi+0x18/0x1c/0x20/0x40/0x60/0x88/0x180`), and since
(bz) also `r13`/`r14`/`r15` with their vtables plus the bytes at `rdi+0x84` and `rdi+0x8c`. The two bytes are
needed because an object can hold its `Widget` base at `+8`: `Widget::SetVisible` stores visibility at
`Widget+0x84` (`0x405d3828`), so on the object the vtable names that byte is `+0x8c`, and `+0x84` of the object
itself is some other field. Reading only `+0x84` gives a false "hidden".

Since (jq) a hit line starts with `hit=N/cap`: the site reports once by default, and
`P2_BREAK_HIT_CAP=<n>` (2..1024) single-steps and re-arms it for a bounded run of hits, which is how the
publish and the detach were separated on the same address.
