# Environment

Every variable the port reads is `P2_*`. A name that is set but unknown is
reported in the log (a typo should not be silent), and the log's `Environment:`
line lists the ones in effect.

| Variable | Values | Status | Meaning |
| --- | --- | --- | --- |
| `P2_GAME_DIR` | path | planned | game folder, when not passed on the command line |
| `P2_LOG` | comma list: `loader`, `fios`, `gnm`, `audio`, `pad`, `vulkan`, `all` | planned | trace categories |
| `P2_LOG_FILE` | path | planned | write the log to a file instead of stderr |
| `P2_SKIP_CHECK` | 0/1 | planned | skip the dump check (title id, `APP_VER`) |
| `P2_HEADLESS` | 0/1 | planned | boot without a window or swapchain (tests, CI) |
| `P2_RENDER_SCALE` | float | planned | render scale for the presenter; 1.0 is native |
| `P2_VSYNC` | 0/1 | planned | present with FIFO (1, default) or MAILBOX (0) |
| `P2_READBACKS` | 0/1/2 | planned | GPU-written memory reads: 1 correct (default), 2 precise and slow, 0 off |
| `P2_RSB_TRACE` | 0/1 | done | log every seek/read on a `main.rsb` handle with its offset and size; the M2 exit-criterion proof (docs/MODULES.md) |
| `P2_NET_LOG` | 0/1 | done | print the first calls of each `libSceNet` entry and of the `libScePosix` socket entries with their arguments and results (`sceNetSocket` family/type/descriptor, `sceNetSetsockopt` option and value, `bind` and its answer, the resolver's name and address); three lines per entry. It is how the guest's RakNet socket was named as a P2P one (`type 6`) and how `bind(fd -1)` was read (docs/BOOTLOG.md (mn)) |
| `P2_GPU_DUMP` | 0/1 | done | write every decoded command buffer and every distinct shader binary the guest binds to `P2_GPU_DUMP_DIR` (default `out/dcb` and `out/shaders`); `tools/gpu_dump.py` reads them back (docs/GRAPHICS.md) |
| `P2_GPU_DUMP_DIR` | path | done | one directory for both dump kinds instead of the two defaults |
| `P2_GPU_DUMP_SKIP` | n | done | skip the first n command-buffer submissions before writing any; the default cap of 64 covers about 32 flips, so a late window (the front-end screen, flips 47-552) can only be read with a skip (`P2_GPU_DUMP_SKIP=200` starts at about flip 100). Files are named by submission index (2026-12-09 (mp)) |
| `P2_GPU_DUMP_CAP` | n | done | how many submissions are written (default 64) |
| `P2_GPU_XFORM` | 0/1 | done | fetch the first `IT_DRAW_INDEX_AUTO`'s vertices through the guest's own resource descriptors, run the guest vertex program over them and print input and clip-space output; writes `vs.bin`, `constants.bin`, `vertices.bin`, `draw.txt` to `out/xform/` for `tools/gpu_xform.py` (docs/GRAPHICS.md) |
| `P2_GPU_RASTER` | 0/1/2 | done | assemble the first draw's strip, apply the guest's own viewport, shade the covered pixel centres and write `CB_COLOR0_BASE`; 1 = the guest's own colour, 2 = a labelled diagnostic magenta (the guest paints black here); writes `out/xform/raster.txt` for `tools/gpu_raster.py` (docs/GRAPHICS.md) |
| `P2_PROFILE` | 0/1 | done | 5 ms `SIGPROF`/`ITIMER_PROF` sampling with RIP mapped back to guest addresses; prints the hottest guest addresses and the running sample total every five seconds, plus one line per host thread (the address it sat in) and the last import call that thread entered, which is what identifies a thread blocked inside an HLE call (docs/TOOLING.md) |
| `P2_WATCH_NID` | comma list of NIDs | done | prints every call to those NIDs with no budget, so "this export is never called" is measurable |
| `P2_SYNC_TRACE` | 0/1 | done | first wait and first signal per condition variable, with the guest caller and whether the runtime knows the object: the probe that separates "parked forever" from "the runtime drops a wakeup" |
| `P2_THREAD_TRACE` | host tid, `decomp`, or 0/1 | done | every import call made by one host thread (bounded to 600), for reading a blockaded thread's last calls; get the tid from `P2_FIOS_TOTAL` or the thread dump, or pass `decomp` with `P2_PROFILE=1` to follow the thread whose samples land in the decompressor; `1` instead prints a line when a guest thread body returns, which separates "this worker finished" from "this worker is parked" (docs/BOOTLOG.md (ek)) |
| `P2_FIOS_READ_BT` | n | done | walks the guest frame-pointer chain for the first n fios reads and for the first few past 288 MB, so the loader function that issued the last read is named from the run rather than inferred (docs/TOOLING.md) |
| `P2_SEM_BT` | 0/1 | done | guest frame chain at the first wait on each semaphore: names the engine worker behind a parked `sem_wait` (docs/TOOLING.md) |
| `P2_POSTER_POLL` | 0/1 | done | samples the poster object's `+0x19` on every `sceSystemServiceGetStatus` call (~600/s) and prints cumulative non-zero counts, so "never set" is distinguishable from "not set right now" (docs/TOOLING.md) |
| `P2_TRACE_LOADER` | 0/1 | done | arms on the first `libSceFios2.sceFiosFHOpen*` and prints the next 400 import calls with four arguments, the guest return address and, for an unimplemented import, its NID and base64 name (docs/TOOLING.md) |
| `P2_FIOS_TOTAL` | 0/1 | done | cumulative bytes the guest has read through `sceFiosFHRead*`, reported every 64 reads: the measurement that distinguishes a slow resource load from a stopped one |
| `P2_GPU_STATE_TOGGLE` | ms | done | alternates `is_in_background_execution` every `<ms>` to prove the app's `AppStateChanged` callback fires; the default reports foreground first with a 1.2-1.6 s background window (the 1 -> 3 -> 1 pair a console produces behind its splash) |
| `P2_GPU_MEMSCAN` | 0/1 | done | once, after the first composed frame: scan every direct-memory pool and the guest arena page by page and report how many pages hold non-zero dwords, with the first such page's GPU word and eight dwords; answers "did the guest upload texture data into GPU memory" (docs/GRAPHICS.md) |
| `P2_GAME_CALLER` | 0/1 | done | prefix every `[game]` line with the guest instruction it came from (`<rip> tid=<host tid>`) and, for a line containing `WARN`, the guest frame chain; names the code behind a guest message that has no symbol table, which is how the image loader's warnings were traced to `0x83d4b2` (docs/BOOTLOG.md (ej)) |
| `P2_GUEST_STACK` | 0/1 | done | every 5 s after 12 s, walk the presenting thread's guest frame chain and print the addresses (docs/BOOTLOG.md (ek)) |
| `P2_LOAD_STATE` | 0/1 | partial | once, scan writable mappings for a resource-group name record; **ineffective on this title** — only the image string table is reachable, the group directory is not (docs/BOOTLOG.md (ek)) |
| `P2_APP_STATE` | 0/1 | done | once a second from 12 s, read the app object through the guest global `0xca8330` and print its frame-decision state (`+0x668` mode, `+0x634` step, `+0x6ee`/`+0x6ef` loading pair, `+0x42d`/`+0x42e` quit, `+0x1e4` display bits, `+0x5f8` frame time); then the driver object at `app->[0x10]` with the length of its parked-delegate queue (`(end-begin)/0x30` at `+0x140`), its own `+0x1e4` pending bits and `app+0x69e`, the flag the parked callback tests (docs/BOOTLOG.md (el), (kj)); then the front-end router at `switch+0x1a8` with its vtable, `+0x78` index, its raw header qwords, the 8 layer slots at `+0x30` and the first three screen records at `+0x10` with their show/hide gates (docs/BOOTLOG.md (mh), (mi)) |
| `P2_SM` | 0/1 | done | at the controller's state-0 gate site (`P2_BREAK_GUEST=0x351c0d`), print the screen manager behind `[ctl+0x60]`: pending transition `+0x80`, ready byte `+0x88`, current screen `+0x90`, timer `+0x48`, and the pending transition's own vtable, readiness slot (`[vt+0x50]`) and `prev`/`next`; then arm the object write watch over `+0x80..+0x98`, so the store that sets or clears the pending transition is named with its guest PC (docs/BOOTLOG.md (mg)). Read-only, one shot |
| `P2_APP_DIFF` | 0/1 | done | on every `P2_APP_STATE` sample, print only the app-object dwords that changed since the previous sample, old -> new, so a state machine that stops advancing is read as the fields that stop changing (docs/BOOTLOG.md (kh)) |
| `P2_TASK_DUMP` | 0/1 | done | print the driver object's two listener vectors (`+0x118/+0x120`, `+0x28/+0x30`, stride 0x30) with each entry's callback `*(entry+0x28)`; the driver is named from the `P2_CODE_COUNT` hit (docs/BOOTLOG.md (kh)) |
| `P2_CODE_COUNT` | hex offset | done | repeatable fetch probe (the value is an **offset** into the image: `img->base` 0x40000000 is added, so a full guest address protects `0x80000000+` and prints `NOT armed` with errno): the page is `PROT_NONE`, each hit logs `rdi rsi rdx rcx rax rbx` and the pushed return address, then one single-stepped instruction restores it. `P2_CODE_COUNT_MAX` (default 8) caps reports; `P2_CODE_COUNT_PEEK=1` dumps four qwords at `rdi`, `P2_CODE_COUNT_PEEK_ADDR=<hex>` eight qwords at a fixed guest address, since relocation-filled tables read as zeros in the file (docs/BOOTLOG.md (kh)) |
| `P2_CODE_COUNT_PEEK_OFF` | hex | done | at a `P2_CODE_COUNT` hit, read eight qwords at `rdi+off`, for the fields of the hit's object that the first four qwords do not reach (docs/BOOTLOG.md (ki)) |
| `P2_CODE_COUNT_PEEK_PTR` | hex off[:hex extra] | done | at a hit, follow the pointer at `rdi+off` (adding `extra`) and read eight qwords there; the screen table and other registries sit behind one heap indirection whose address changes every run (docs/BOOTLOG.md (ki)) |
| `P2_CODE_COUNT_PEEK_REG` | reg[:hex off] | done | at a `P2_CODE_COUNT` hit, read eight qwords at the named register (`rdi`, `rsi`, `rdx`, `rcx`, `rax`, `rbx`) plus an optional offset. The copy/insert helpers take the container in `rdi` and the element they copy in `rsi`, so "is the list this copies from empty?" cannot be asked with the rdi-based peeks (docs/BOOTLOG.md (km)) |
| `P2_PEEK_SCAN` | hex start:hex qwords:hex want | done | at the first `P2_CODE_COUNT` hit, report every qword in the range equal to `want`; pointers live in relocated tables the file shows as zeros, so this is how a virtual slot for a known address is found (docs/BOOTLOG.md (ki)) |
| `P2_GPU_SURFACE_DUMP` | 0/1 | done | write the raw bytes of the surfaces a layout question is about: the composite surface the present copy samples (`out/surface-<word>.rgbx`, once past flip 900), the decoded atlas (`out/atlas-<word>-<w>x<h>.rgba`) and the guest's own bytes for it (`out/atlas-raw-<word>.bin`). The PS4 tile order was found with these dumps (docs/BOOTLOG.md (nf)) |
| `P2_GPU_FENCE` | 0/1/2 | done | perform the memory writes the pipeline names (`IT_EVENT_WRITE_EOP/EOS`, `IT_WRITE_DATA`) at retire: 1 = store, 2 = report the destination and value only; off by default (docs/MODULES.md) |
| `P2_GPU_UI_TRACE` | 0/1 | done | print the compose chain: every write into the present chain's surfaces, the quad/UV rectangle, the tint, the viewport, the vertex buffer's own vertices and UVs, the vertex program's user data and matrices (docs/BOOTLOG.md (ng), (nh), (ni)) |
| `P2_GPU_UI_TRACE_AFTER` | n | done | start `P2_GPU_UI_TRACE` at draw `n`; the loading phase alone fills the trace's line caps, so the title-screen frames can only be read with it (`P2_GPU_UI_TRACE_AFTER=30000`) (2026-12-09 (ni)) |
| `P2_GPU_DRAW_CENSUS` | draw number | done | one line per draw from that number on (600 line cap): target, sampled T#, source size and format, vertex count, primitive, the quad's own pixel rectangle, the UV rectangle, the position buffer base and stride, the VS user data, the kappa V# and its matrix. It prints **before** the target and budget gates, so it answers "what the guest submitted" rather than "what the port chose to run"; this is how (nl) measured that a front-end frame is 580 draws with one shared launch state (2026-12-09 (nl)) |
| `P2_GPU_VS_AT` | draw, `a-b`, or `bad` | done | at the named draw(s), or at the first three draws whose quad is not the whole target, print the descriptor table the draw's own user data names, the three descriptors, each vertex's bytes, the port's slot-0/slot-1 fetch and the program's own exported parameter. This is the probe that proved the capture point is not the defect: the guest's program fetches the same bytes at the same address (2026-12-09 (nn)) |
| `P2_GPU_GEOM_HIST` | 1 | done | the distribution of draw geometries over a whole run - position buffer, quad rectangle, UV rectangle - reported every 20,000 draws in 16 rows with the rest counted as `other`, so a run says how many *distinct* geometries it produced (measured (nn): 139,651 of 140,000 draws are one full-target quad) |
| `P2_GPU_SH_DIFF` | draw | done | the shader and uconfig words that change from one draw to the next, for twelve draws from that number (measured (nn): 0 words between draws #91 and #99) |
| `P2_PAD_TEST_PRESS` | hex mask | done | hold the given pad buttons down for the whole run, to ask whether the guest reacts to a press at all (`P2_PAD_TEST_PRESS=4000` is Cross). A test input, not a controller; a run that uses it says so (docs/BOOTLOG.md (ni)) |
| `P2_PAD_DUMP` | 0/1 | done | print the pad bytes the guest would read, once a second; the run's exit line always reports the read count and the last button mask (docs/BOOTLOG.md (ni)) |
| `P2_DMEM_MB` | integer | planned | direct-memory budget past the game's own |
| `P2_CAPTURE` | path.ppm | planned | dump the next presented frame |
| `P2_VK_VALIDATION` | 0/1 | planned | enable Vulkan validation layers when present |
| `P2_PATCH` | set name | planned | equivalent of `--set`, repeatable |

Rules:

- Defaults are the correct ones. A variable exists to diagnose or to trade
  correctness for speed, never to make the game work when it otherwise does not.
- Nothing here is read before the log is up; a variable that changes start-up
  behaviour is reported first.
- `P2_HEADLESS` must not require a GPU: the HLE tests run with it on a build that
  has no Vulkan at all.
