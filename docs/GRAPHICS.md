# Graphics

## What the game asks the GPU to do

Peggle 2 is a 2D title on the PopCap *Sexy* engine. Its GNM usage is narrow:
textured quads and triangles, text glyphs, render-to-texture for UI compositing,
and a few full-screen effects during fever modes. No deferred passes, no compute
pipelines of its own, no pre-computed motion vectors.

That should make this the cheapest part of the port — but only if the command
processor is correct, because a 2D renderer fails in a way that hides: a wrong
texture format draws garbage rather than crashing.

Evidence to collect before writing the renderer (phase G0):

- Count of `libSceGnmDriver` submits per second and the size of each command
  buffer. Large, few buffers means a batch-oriented path; many small ones means
  per-quad submission and a per-draw cost that matters.
- Which shader binaries exist (`libSceShaderBinary` validates a header with
  `codeSize`), how many bytes of GCN code, and how many distinct binaries.
- Whether `sceGnmDrawIndexAuto`/`sceGnmDrawIndex` dominate (likely) and whether
  compute dispatches appear at all.

## Translation pipeline

```text
guest command buffer (PM4) ─► cp/ decode packets, build state
                              ├─► gcn/ decode shader machine code
                              │        └─► shader/frontend ─► SPIR-V ─► vk pipeline
                              ├─► render/ render targets, textures, samplers
                              └─► vulkan/ submit in stream order, fences after completion
```

| Stage | Notes for this title |
| --- | --- |
| Command processor | Must preserve stream order: a PS4 buffer interleaves draws, clears and resource writes. Fences are written when the GPU has really finished, not when the CPU queued the work. |
| GCN decode | A small subset is enough at first: the instruction groups the game's binaries actually contain. Log unknown opcodes with the shader id instead of guessing. |
| Shader translation | GCN → SPIR-V. No tessellation, no geometry stage expected; vertex fetch from user data is the hot path. |
| Textures | Likely `BC1`/`BC3`-free: a 2D engine of this vintage usually ships RGBA8 and DXT. The RSB group table will say — decode it in `tools/` and list the formats actually present before implementing a tiling path. |
| Presentation | 1920×1080, vsync on, no upscaler. FSR/DLSS are out of scope; adding them to a 2D game is a non-goal. |
| Reads back | The engine may read a render target (screenshot, UI composition). `BB_READBACKS`-style control from bbport is the model: default correct, opt-in fast. |

## What to vendor

Take from shadPS4's video core (GPL-2.0), as bbport did:

- **Take close to upstream:** PM4 packet decoding, GCN instruction tables, the
  SPIR-V emitter's instruction coverage, resource formats and tiling helpers.
- **Rewrite:** the memory model (bbport's in-place GPU view of guest memory is
  the right one for a PC port; shadPS4's copy-and-sync model is for an emulator),
  the presenter, and anything that exists purely for emulator settings.
- **Drop:** upscalers, frame generation, occlusion query emulation beyond what
  the game uses, video decode (Bink runs on the CPU here).

`gpu/VENDOR.txt` records every file taken and its local changes.

## Early exit criteria (phase G1)

- The game's own first clear colour appears, then its first texture, then its
  first frame of the PopCap logo without a validation error.
- `P2_LOG=vulkan` shows no `VUID-` messages for a minute of menus.
- A frame capture (`P2_CAPTURE=frame.ppm`) matches a reference from a shadPS4 run
  closely enough to see the same layout — pixels will differ, geometry must not.

## G0 evidence, measured (2026-12-06, dq)

`P2_GPU_DUMP=1 ./build/src/p2boot CUSA00743 --timeout 12` writes the guest's own submitted work to `out/dcb/`
and `out/shaders/`; `python3 tools/gpu_dump.py out/dcb out/shaders` decodes it. The numbers below come from one
such run and are the starting point for the renderer, so nothing in this section is an estimate.

| Question G0 asked | Measured |
| --- | --- |
| submits per second, buffer size | 2 buffers per presented frame (7,108 B DCB, 1,144 B CCB), 542 packets, 8 draws by the settled rule below (the (dq) reading of 497 is withdrawn); and, run to run, either the one-flip stall of BOOTLOG (dp) or a presenting loop at 37-46 flips/s with 16 all-black frames written |
| shader binaries and size | three programs bound: `vs` 132 bytes of code (28 instructions), `ps` 64 bytes (13), `ps` 120 bytes (26); all carry `0xBEEB03FF` |
| which draws dominate | `IT_DRAW_INDEX_AUTO` only, 8 per buffer, 4 or 6 indices with 2 instances each; no `IT_DRAW_INDEX`, no compute queue |
| texture sampling | yes: the textured PS issues one `IMAGE_SAMPLE` with `dmask=15`, `srsrc=s0`, `ssamp=s0`; the resource and sampler descriptors therefore arrive in the user SGPRs, not as immediate state |
| render target | `SET_CONTEXT_REG 0x318` (`CB_COLOR0_BASE`) is written twice per frame (`0x19fdbf80`, then `0x19fbcd80`), which is the address `sceVideoOutSubmitFlip` presents today |

What the vertex shader rules out, and what it needs: the transform is a plain 4x4 multiply of a 4-component
position (`S_BUFFER_LOAD_DWORDX4` x4 from `s4`, then 4 `V_MUL_F32` and 12 `V_MAC_F32`), with two extra
`V_MOV_B32` and three `EXP` (position 12, interpolants 32 and 33). There is no branching, no loop, no
`MUBUF`/`MTBUF` access and no `DS` in any of the three programs, so a first executor needs
`SMRD`/`SOP1`/`SOPP`/`VOP1`/`VOP2`/`VINTRP`/`MIMG`/`EXP` and nothing else - the exact list `tools/gpu_dump.py`
prints per binary.

### Type-3 packet length, settled (2026-12-06, dr)

**A type-3 packet is `header + count + 2` dwords; its count field is `payload - 1`.** Three independent
measurements in the guest's own bytes fix it, and none of them needs this runtime's own packets:

- the guest's one-value `SET_CONTEXT_REG` writes sit at a 12-byte stride with count `1` and a two-dword payload
  (`+0x0130`, `+0x013c`, `+0x0148`, ... in the dumped DCB);
- its two-value `SET_SH_REG` at `+0x01dc` has count `2`, a three-dword payload, and the next header at `+0x01ec`;
- `IT_NOP` follows the same rule (corrected in (pi)): header + count + 2 dwords, where `count + 1` is the
  body length. A zero-count `c0001000` has one body dword (the CB extent hint or the last word of a bind
  slot); the guest's NOP blocks carry inline data in the body (`0xC0401000` count 0x40) and the driver's
  `WriteNop<11>` is one NOP header plus 11 body dwords (12 dwords).

So `gnm_emit_reg` was writing `nvals + 1` in the count field for every bind packet it produced - one dword too
many - even though the bind slot is 40 dwords for PS (160 bytes) and 29 dwords for VS (116 bytes). The count is
now `nvals`; `gnm_emit_nops` emits one NOP packet with the requested body dwords so the emitter fills the whole
slot, and `Pm4Walker::next` uses the same rule for NOP as for every type-3 packet (see `docs/BOOTLOG.md` (pi)).

Two further rules were needed to reach a defensible end on genuine packets, and `tools/gpu_dump.py` implements the
same three:

- **data is not a packet.** The engine writes its constant buffer inline right behind the shader bind: at `+0x0288`
  the dword `c0401000` decodes as `IT_NOP` with count `0x40`, and the words after it are floats (`3a888889`,
  `3f800000`, `bf800000`, ...). Under the (pi) correction this is a real NOP packet with 65 body dwords that the
  CP skips; PM4 has no type-1 packet and an unknown type-3 opcode or overrun is not a packet, so those stray
  words are still skipped one dword at a time and counted.
- **a zero dword is not the end.** The guest leaves gaps between its frame blocks; the walk reports each gap and
  resumes at the next non-zero dword, and only calls trailing zeros padding when nothing follows them.

Corrected walk of the 7,108-byte DCB from a 12 s run: **542 packets, 8 `IT_DRAW_INDEX_AUTO`, 70 data words
skipped, 47 zero gaps, trailing padding `+0x1acc..+0x1bc4`** - it ends where the guest's data ends. The
`tools/gpu_dump.py` walk, written independently of `gnm_decode_stream`, prints the identical 542/8/70. The earlier
(dp) "497 packets" was the wrong count field reading and is withdrawn; the draw offsets are unchanged
(`+0x66c`, `+0xafc`, `+0xe74`, `+0x1164`, `+0x1454`, `+0x16f4`, `+0x1720`, `+0x1a98`) because the binds themselves
were never misplaced.

### Vertex fetch and the guest vertex program, on the real dump (dr)

`P2_GPU_XFORM=1 ./build/src/p2boot CUSA00743 --timeout 12` (gated, never in the default path) takes the first
`IT_DRAW_INDEX_AUTO` in a submitted buffer and follows what the guest itself programmed for it:

| Step | Measured |
| --- | --- |
| draw | `IT_DRAW_INDEX_AUTO`, 4 indices, 2 instances, `VGT_PRIMITIVE_TYPE` (uconfig `0x242`) = 6, a triangle strip |
| user data | `SET_SH_REG 0x4c` and `0x4e` carry two 64-bit guest pointers (s0:s1, s2:s3); `0x54..0x57` carry a 16-byte buffer-resource record |
| constant buffer | that record's base resolves through the existing `p2_direct_resolve`/`p2_heap_resolve_gpu` path to 16 dwords: `0.00104167 0 0 0 / 0 -0.00185185 0 0 / 0 0 1 0 / -1 1 0 1` - a 1920x1080 pixel-to-clip ortho (`2/1920` and `-2/1080`, translate `(-1, 1)`), exactly the 16 floats the program's four `S_BUFFER_LOAD_DWORDX4` read |
| vertex stream | the pointer at s2:s3 leads to three 16-byte records; their bases (offsets `0x00`, `0x10`, `0x18` of one buffer) resolve to records of 32 bytes whose `+12` word is `1.0` for every vertex - that is the position attribute: `float4` position, packed colour `0xff000000`, three unused floats |
| vertices | `(0,0,0,1)`, `(1920,0,0,1)`, `(0,1080,0,1)`, `(1920,1080,0,1)` |

Since `(os)` those 16 dwords are per-draw data, not module literals. The translated VS declares a
16-float uniform block (set 0, binding 0) with `Offset = dword*4`, and the draw fills it from the
V# base. Four `S_BUFFER_LOAD_DWORDX4` at offsets 0/4/8/12 read members 0-15, so the transform's
pixel-to-clip math is unchanged; the same SPIR-V serves every constant set.

Since `(ot)` the pixel stage's direct user data is per-draw too. A fragment SGPR read of
s0..s15 (SH 0x0c..0x1b) loads member N of a separate 16-float uniform block at set 0,
binding 2 (`Offset = N*4`); `command_processor.cpp` fills it from the draw's pixel user-data
registers and `renderer.cpp` updates the fragment UBO before the draw. A missing block, and a
cache hit whose module has pixel constant reads but no block, fail closed by SGPR, SH register
and count. The module key still contains only program bytes through `s_endpgm`, stage, vertex
components and fetch body, so no constant value can compile or split a module.

Since `(ou)` a translated draw also uses the guest's primitive type. `VGT_PRIMITIVE_TYPE` 4 is a
triangle list and 6 a triangle strip in the pipeline key (`gpu/renderer.cpp:1022-1034`); other
values fail closed by number. The earlier pipeline always used a list, so the real present copy's
four-index strip drew only one triangle: the 320x200 readback showed 32,000 pixels, which is half
of the target's 64,000. The real readback now covers all 64,000 pixels. The flip still presents
the software composed page (`p2_vo_present_flip`), not the translated target.

Since `(ov)` the translated path routes draws to the guest's named colour targets and samples
rendered targets. `CB_COLOR0_BASE << 8` keys a persistent image/framebuffer
(`gpu/renderer.cpp:1153-1211`); the first use is cleared to transparent black, later draws load
the existing content, and layout barriers move the target between colour-attachment, shader-read
and transfer-src (`:1253-1285`). A T# whose base names a rendered target binds that image instead
of detiling guest bytes (`gpu/command_processor.cpp:1141-1155`); a draw that samples its own
target is refused. `CB_BLEND0_CONTROL` bit 30 selects SrcAlpha/OneMinusSrcAlpha colour,
One/OneMinusSrcAlpha alpha, ADD (`:1028-1037`), and the guest viewport 0x10F..0x112 maps onto the
configured canvas (`:1288-1315`). `VGT_PRIMITIVE_TYPE` is a uconfig register and now updates the
pipeline topology in `writeUConfigReg`. In the real guest run the first named target is page
`0x1f9bf8000` (viewport guest 960/960 -540/540), the first blended draw targets `0x1f7cd8000`,
and the first target-sampling draw is flip buffer `0x1fc768000` sampling the page. At flip 400
the last 48 draws are 45 blended page draws followed by the present copy into `0x1fc768000`
sampling the page, and the captured 320x200 target is the title screen at flip 450 (543
quantised colours, 100.0 % lit; 31,154 raw colours), matching the reference's blue `Peggle` and
orange `2`. A draw whose destination is the headless target still transitions a sampled rendered
target to SHADER_READ_ONLY. The presenter still reads the software composed page.
`P2_GPU_DRAW_TRACE=1` prints the last 48
translated draw summaries at readback. `P2_GPU_PRESENT_CAPTURE` now swaps the backend's BGRA
bytes to RGB before writing its PNG (`src/runtime/modules/libvideoout.c:456-465`).

Since `(ow)` the presenter reads the translated Vulkan target instead of the software composed
page. `sceVideoOutSubmitFlip` derives the target key from the presented buffer address
(`(addr >> 8) << 8`, `src/runtime/modules/libvideoout.c:443-450`) and calls
`present_translated_target()` (`:454-517`, called at `:4368`): when the named target exists and
its extent equals the registered surface it reads the target (B8G8R8A8), copies it 1:1 into the
guest's scanout buffer with red and blue swapped, clears the composition's alias record
(`p2_gnm_present_alias_clear`, `libgnmdriver.c:4997-5001`) and lets the frame dump pass
(`:585`). A missing target or an extent mismatch leaves the buffer untouched (fail-closed, no
scaling); `P2_GPU_PRESENT=0` disables the copy. Readback is by key:
`Renderer::renderTargetInfo()` (`gpu/renderer.cpp:1724-1741`) and
`p2_gpu_target_extent`/`p2_gpu_read_target` (`gpu/p2gpu.cpp:319-365`, `:392`, C API
`:1045-1060`). The backend's headless canvas defaults to the registered surface
(`p2_vo_surface()`, 1920x1080 here) and falls back to 320x200 when none is registered
(`src/runtime/modules/libgnmdriver.c:16355-16378`). In the guest run at 1920x1080 the log says
`[gnm] Vulkan backend ready: 1920x1080 headless` and
`[hle] flip #1: presented the translated target 0x1fb160000 (1920x1080) instead of the software
page`; 8 flipped frames at flips 450-457 are 1920x1080 and 7 of them carry the Vulkan title
(median 1,340 quantised colours at a common 1280x720 grid, 100.0 % lit, colour ratio 0.984
against the reference; one white flash frame, as the reference also has).

Since `(ox)` the presenter's readback is persistent and the translated draw ring has two slots.
`gpu/p2gpu.cpp:428-540` reuses one host-visible staging buffer, command buffer and fence for
readback and prefers a `HOST_CACHED` memory type; `readImageLocked` (`:541-617`) records
alloc/record/submit+wait/host separately. Measured in `/tmp/ox_before.log` vs
`/tmp/ox_finalrate.log`: host readback copy 68.55-71.72 ms -> 0.54-0.60 ms, presenter read
68.90-72.06 -> 0.65-0.70 ms, presenter copy 2.47-2.72 ms. `gpu/renderer.cpp:1245-1300`,
`:1629-1693` uses a two-slot translated draw ring with per-slot UBO/vertex/index buffers and
descriptor texture latching, a same-target colour barrier, and only the slot's own fence wait;
`gpu/renderer.hpp` holds the per-slot state and `fence_in_use_`; fences are reset only right
before submit, and headless/swapchain draws wait all slots instead of sharing the cleared
target concurrently. `gpu/renderer.cpp:1792-1838` destroys the replaced `bound_image_` after
`waitAllDrawSlots()`, and `destroyImage`/`destroyBuffer` (`:612-638`, `:416`) wait all slots
before destroying the view/sampler/image, erase the image from `images_` and subtract its
bytes; this stops the `amdgpu` command-submission ENOMEM caused by
leaked 2048x2048 BC3 images (256 tracked images / 5,247,451,830 bytes in `/tmp/ox_memdiag.log`).
`src/runtime/modules/libvideoout.c:468-570` shares `swap_bgra_row`, `read_translated_target`,
`p2_vo_present_translated_pixels` and `p2_vo_present_translated_target` with capture, and
`vo_gpu_cost_report` (`:605-631`) prints `[gpu-cost]` under `P2_GPU_FLIP_COST`.
`tests/test_presenter_copy.c` (ctest `presenter_copy`, `tests/CMakeLists.txt:229-232`) covers
pitch/padding, BGRA -> R,G,B,A order, extent mismatch, missing target and alias clear. Final
runs: `/tmp/ox_memfix.log` 682 flips, `/tmp/ox_scan.log` 632 flips with 64 frames at flips
450-513, `/tmp/ox_finalrate.log` 388 flips, `/tmp/ox_default.log` 362 flips all from the
translated target; title-phase last-16 medians 81.0, 84.1 and 81.9 ms (11.89-12.34 flips/s)
versus 115.8 ms in `(ow)`; default compose (software composer plus translated target) 860.4 ms
(1.16 flips/s). 8 contiguous frames from `ox_scan` (frames 35-42, flips 485-492) are 7 title
frames and one white flash, median 1,334 colours, 100.0 % lit, colour ratio 0.979 against the
reference (1,362).

Run over those four vertices, the guest's own program (four `S_BUFFER_LOAD_DWORDX4` into `s0`, `s4`, `s12`, `s8`,
then `V_MUL_F32` x4 and `V_MAC_F32` x12, then three `EXP`) produces

```
vertex 0: in (0, 0, 0, 1)          -> clip (-1, 1, 0, 1)   inside the view volume
vertex 1: in (1920, 0, 0, 1)       -> clip (1, 1, 0, 1)    inside the view volume
vertex 2: in (0, 1080, 0, 1)       -> clip (-1, -1, 0, 1)  inside the view volume
vertex 3: in (1920, 1080, 0, 1)    -> clip (1, -1, 0, 1)   inside the view volume
```

That is the full-screen quad its ortho matrix implies, corner for corner, with `w = 1`: the numbers are sane, not
merely non-zero. `tools/gpu_xform.py` re-reads the same bytes from `out/xform/` (`vs.bin`, `constants.bin`,
`vertices.bin`, `draw.txt`), decodes the program itself and executes it - a second implementation that prints the
same four outputs and exits 0. Its step also records honestly that the program exports targets 32 and 33 from
`v12..v15` and `v8..v11`, which it never writes: those two interpolants carry whatever the hardware left there.

What this proves and what it does not: the address resolution, the descriptor layouts, the fetch stride and the
transform are now measured rather than assumed, and the VS subset is executable. It does not rasterise anything -
there is still no primitive assembly, no clip, no viewport, no PS execution and no write into `CB_COLOR0_BASE`,
so the presented frame remains uniform black. The remaining unknown for the next draw is that `s4..s7` (the window
whose descriptor the program's SMRD base names) is not re-emitted in this buffer at all; the per-frame record the
guest writes is the one at `0x54..0x57`, and the executor reads the 16-record descriptor, which is the only one
on the buffer with exactly 16 records.

### Raster stage: primitives, viewport, colour write (2026-12-06, ds)

`P2_GPU_XFORM=1 P2_GPU_RASTER=1` (gated) carries the first draw to memory: it assembles
`VGT_PRIMITIVE_TYPE` 6 as a strip (`t, t+1, t+2`), applies the viewport the guest itself writes -
`PA_CL_VPORT_XSCALE` = 960, `XOFFSET` = 960, `YSCALE` = -540, `YOFFSET` = 540, written as one
six-dword block at `+0x4b8` - shades each covered pixel centre with an edge-function test at
`(x+0.5, y+0.5)`, and stores RGBA8 at `CB_COLOR0_BASE` (context `0x318`) with the pitch the video
port registered. `P2_GPU_RASTER=2` is the same path with a labelled diagnostic colour, which exists
because the guest's own colour here is black (below); it never claims to be the guest's.

Measured for draw #1 (12 s run): 2 triangles from 4 vertices, **2,073,600 samples covered, bbox
(0,0)-(1919,1079)**, and a readback of the target memory finds **2,073,600 pixels of the written
colour at exactly that box** - placement, not merely non-zeroness. `tools/gpu_raster.py` re-derives
the quad, the two triangles, the sample count and the box from `out/xform/` and compares them with
what the run recorded: match.

**Why the guest's colour is black.** PS user data `SH 0x0c..0x17` is zero in every draw of every
frame in this window (no texture, sampler or constant bound), and the bound program's inputs are
the VS's `EXP 32` (`v12..v15`) and `EXP 33` (`v8, v9, v4, v5`) - registers the vertex program never
writes, because it computes the position into `v0..v3` and overwrites `v4/v5` with -1. On hardware
a fetch shader fills those; this runtime has none, so the packed colour is `00000000`. The vertex
data agrees: all 358 draws of a run carry `ff000000` at record `+16`, i.e. opaque black.

**Target routing, corrected (dt).** (ds) said the engine never composites into scanout. It does,
and the error was the unit: for the composition draws this engine stores `CB_COLOR0_BASE` in
256-byte units, so `(target << 8) & 0xffffffff` is the word `sceVideoOutRegisterBuffers` was given.
Measured in two runs: draw #8's `0x25647680` shifts to `0x64768000` = buffer 0's word, draw #47's
`0x25631600` shifts to `0x63160000` = buffer 1's. Draws #1-#5 and #9 name offscreen allocations.
`tools/gpu_targets.py` re-derives the mapping from the recorded words and agrees. The scanout
comparison always tries that unit first, then the value as given and its low 32 bits
(`p2_vo_buffer_address` exposes the registered addresses).

**What the composition draw binds (du).** `[bind]` prints each presented-target draw's own state:
draw #8 binds VS `0x…ffff00` and PS `0x…fffe00`, and its pixel-stage user data is not empty -
`SH 0x10..0x13 = 81a9bf80 00a00000 010dc77f 94a00f2e`, a resource descriptor whose base resolves in
the guest's pools. So `(ds)`'s "PS user data is all zero" describes draw #1 only. The frame is still
black because that descriptor names an **offscreen target this runtime never renders into**: only
draw #1 reaches the raster stage, and every other draw bails on the single-descriptor constant rule
(`229,152` bails in a 45 s run). Producing the guest's content therefore needs the whole frame's
draw list executed - attributes, constants, textures, blending - which is the vendored `gpu/` core
AGENTS.md plans, not a per-draw patch.

**The flip collapse, measured (dw) and fixed (dx).** The 0.1-0.2/s collapse is the guest polling
`sceSystemServiceReceiveEvent` (import 194): 48,592,694 calls in 15 s with the same stack buffer,
each answered 0 because the export is unimplemented, and the guest never submits frame 2. Runs in
which that loop is absent hold 50.3-50.9 flips/s with 16 frames. (dx) found the loop's bound: it is
the first int of the record index 193 (`sceSystemServiceGetStatus`) writes, and that export was
unimplemented, so the bound was stale stack and only sometimes positive. With the record written
(`event_num` 0) the loop is never entered: twelve consecutive 20 s runs, six of them gated, hold
53.9-54.8 flips/s with 16 frames and no collapse. The binding wall below is now the only thing
between this port and guest pixels.

**The binding wall, measured (dv).** `[bind]` resolves the composition draw's pixel-stage resource
descriptor: `SH 0x10..0x13` = `{a8d9bf80 00a00000 010dc77f 94a00f2e}` for draw #8 and
`{a8d88900 ...}` for draw #47 - the surface word the `IMAGE_SAMPLE` reads. The vertex program's user
data pointer (`SH 0x4c:4d`) does **not** hold a descriptor table at these draws: its first dwords are
the vertex program's own SMRD instructions (`c0860300 c0880304 c08a0308 bf8c007f`), so the
"16-record descriptor" rule cannot be replaced by walking that region. Resolving it needs the
user-data mapping the GNM frontend performs; guessing it would put pixels in the frame the guest did
not produce.

**What still blocks a presented frame.** No draw but the first reaches the pixel stage. The
constant buffer is picked by "the only descriptor with 16 records" and the vertex stream by "records
whose `w` is 1.0", rules that only hold for draw #1's simple quad; every other draw bails
(`no 16-record descriptor resolves: no constant buffer`, 159 times in an 8 s run). The composition
draws bind their constants through the descriptor offsets their own SMRD instructions name, and
their pixel stage samples a texture through `IMAGE_SAMPLE` with a T# this runtime does not fetch,
so writing a constant there would not be the guest's colour. That is the next pass's work, not a
colour to invent.

### The composition draw's user data, T# and sample (2026-12-07, dy)

**The mapping, settled from the program's own instructions.** The vertex program bound at `SH 0x48`
is a trampoline: `S_MOV_B32 vcc_hi, imm` then `S_SWAPPC_B64 s[0:1], s[0:1]`. Its first source is
`s0:s1` = `SH 0x4c:4d`, so that pair holds the **address of the vertex program body** (`0x…ffff88`),
not a descriptor table; the swap leaves the return address there and the body ends with
`S_SETPC_B64 s[0:1]` (`0xbe802000`). (dv) read the body's bytes as "the pointer holds SMRD
instructions": they are the body, which the swap enters.

| Step | Field read | Value |
| --- | --- | --- |
| vertex body | `S_SWAPPC_B64` source, `SH 0x4c:4d` | `0x7f…ffff88`, begins `S_LOAD_DWORDX4 s12, s[1:2], 0` |
| body return | last instruction | `S_SETPC_B64 s[0:1]` |
| vertex constants | `S_BUFFER_LOAD_DWORDX4` `sbase` | 4 (`SH 0x50`), offsets 0/4/8/12 **dwords** |
| per-frame descriptors | `SET_SH_REG` | `SH 0x4e` attribute table, `SH 0x54` V# `{base, 00100fc9, 4, 20077fac}` |
| pixel resource | `IMAGE_SAMPLE` `srsrc` 1 (4-SGPR units) | `s4..s7` = `SH 0x10..0x13` |
| pixel sampler | `IMAGE_SAMPLE` `ssamp` 3 | `s12..s15` = `SH 0x18..0x1b` |

The SMRD offset being a dword index is what makes the four loads tile a 16-dword matrix instead of
overlapping, and that row set is the one the (dr) transform verified. The pixel-stage windows are
confirmed twice over: the instruction's own `srsrc`/`ssamp` fields name them, and the guest's
`SET_SH_REG 0x010`/`0x018` packets write exactly those registers immediately before the draw.

**The sampler's filter (measured 2026-12-14 (od)).** The S# in that window decides how a texel is
read, and the port now obeys it. Fields are the vendored reference's (`shadPS4
src/video_core/amdgpu/resource.h`, `union Sampler`): `xy_mag_filter` at bit 20 and `xy_min_filter` at
bit 22, two bits each, with `Filter` = Point 0, Bilinear 1, AnisoPoint 2, AnisoLinear 3. This title
binds exactly two S# words in a whole run, `{00000000 00fff000 01500000 00000000}` (58,859 sampled
draws) and `{00007012 00fff000 05500000 00000000}` (9,719), and both read mag 1 / min 1, i.e.
**bilinear**; an anisotropic mode is sampled bilinearly here, because the port has no anisotropy. The
software sampler (`quad_texel()`, `libgnmdriver.c`) is the only place the filter is applied, so a draw
whose descriptor says Point keeps the point sample it always had.

**The T#, decoded and sampled.** `{1641bf80 00a00000 010dc77f 94a00f2e}` gives base `0x1641bf80`,
DW2 `0x010dc77f` = `0x77f+1` x `0x437+1` = 1920x1080, DW1 bits 25:20 = 10 = `8_8_8_8`, m_type 0,
tiling_index 15. The base word equals the `CB_COLOR0_BASE` of the draw that paints the surface, and
that register is a 256-byte unit (the flip registered `(word<<8)&0xffffffff`), so the sample address
`base<<8` is the surface, and the stage reports both the reading it took and whether the word is a
colour target this frame's draws named (it is; `tools/gpu_shade.py` re-derives the same decode from
`out/dcb` alone).

`P2_GPU_SHADE=1` then runs the draw's pixel work from those descriptors: 2,073,600 covered pixel
centres (bbox (0,0)-(1919,1079)), coordinates interpolated from the attribute the program's
`V_INTERP` names, RGBA8 sampled from the surface, the program's four `V_MUL_F32` and two
`V_CVT_PKRTZ_F16_F32` applied, RGBA8 written to the draw's `CB_COLOR0_BASE`. Measured: **2,073,600
samples, 0 with a non-black texel, 0 composed pixels non-black**.

That is the guest's answer, not this runtime's: the surface holds no non-black pixel because only
draw #1 of the frame reaches the raster stage here, every draw of the run carries `ff000000` as its
colour attribute, and the composition program's scales come from SGPRs the guest never writes
(`SH 0x0e/0x0f` are 0). Two open items follow from the measurement rather than from a guess: the
surface's tile mode (`CB_COLOR0_ATTRIB` 0x14a, T# tiling_index 15) has to be reconciled with the
linear RGBA8 layout this stage writes and reads, and the vertex constant window the program names
(`SH 0x50`) is not the window the guest fills.

### Every draw of the frame, and where its constants come from (2026-12-07, dz)

(dy) blamed the black frame on this runtime's ordinal guard; that guard is gone, and the frame is
still black for a reason measured over every draw of a run.

**Why draws after the first stopped, and the fix.** The per-draw state dump shows draw #1's constant
window `SH 0x54` declaring **16 records** and every later draw's declaring **4**, while both bases
hold the *same* 4x4 (`3a888889 0 0 0 | 0 baf2b9d6 0 0 | 0 0 3f800000 0 | bf800000 3f800000 0
3f800000`) - the full-screen ortho, 1/960 by -1/540. The runtime had required 16 records, so every
draw after the first returned "the constant window does not resolve". The matrix now comes from the
first 16 dwords at the base of the V# the draw writes at `SH 0x54`, whatever record count it
declares; the program-derived address and the 16-record window remain as a logged fallback. That
reconciles the two windows instead of leaving them as alternatives: they are the same buffer in two
shapes, and the record count is not what decides whether a draw has constants.

**Every draw paints its own target.** Routing is the guest's `CB_COLOR0_BASE`, not the draw's
ordinal: draw #1 paints the display surface, draw #2 its own offscreen target, and each reports the
target it resolved and a readback of what it wrote.

**The composition's four multiplies.** The source field names SGPR s2/s3/s4/s5, and the guest's own
state rejects that reading: its pixel user block holds descriptors only (s4..s7 the T#, s8..s11 the
V#, s12..s15 the S#) with s0..s3 the zero the engine writes once per draw, and the solid program the
same engine ships declares two user SGPRs in `SPI_SHADER_PGM_RSRC2_PS`, so it cannot address s2 or s4
at all. The multiply is the sampled texel times the interpolated PARAM0, so the composition is its
texture modulated by the vertex colour; the stage computes that and prints the rejected SGPR reading
with its numbers beside it.

**The instruments.** `P2_GPU_DRAWSTATE=1` prints, per draw, the `CB_COLOR0_BASE`, the bound VS/PS,
all three descriptor windows with their decoded V#, the 16-dword matrix and the three attribute
records; `[tally]` counts distinct attribute-table pointers and colour dwords over every draw of the
run; `P2_GPU_PAINT_MAX` (default 48) bounds how many draws the software paint path measures, because
a full-screen draw costs 2,073,600 shaded pixels and this engine submits about ninety per frame.

**What the guest submits.** Over 40 s: 134,359 draws, **two** attribute-table pointers in the whole
run, and one colour dword at +16 for all of them, `ff000000`. Every draw carries the same full-screen
ortho, so each is a full-screen quad: ~90 per frame into ~45 colour targets, 2 command buffers per
frame, 1478 flips at 55.6/s, and the composition's own sample reports the surface it reads as
`1920x1080 holds 0 non-black pixel(s)` with all 2,073,600 samples black. The engine is clearing its
targets to opaque black and presenting; its content pass never runs in 40 s.

### The guest's own bytes answer the "only clears" question (2026-12-07, ea)

(dz) concluded from the runtime's counters that the guest submits only clears. That claim rested on the
driver's own mirror, so it is re-derived here from the dumped command buffers by a reader that shares
no code with the driver (`tools/gpu_perdraw.py`, which replays the PM4 writes and prints the raw
`CB_COLOR0_BASE`, the `SH 0x54` V#, its record count, the `SH 0x4e` attribute table and the `SH 0x10`
T# at each draw).

**The state does change per draw, in the guest's bytes.** Draws 1..5 of one command buffer:
`CB 48d1bf80, 48cfcd80, 48cfc400, 48cfba80, 48cfb100` with the V# moving from `dfe0012c` (16 records)
to `dfe007d8` (4). Over 1190 draws in 32 dumps there are exactly **16 distinct**
`(CB, V#, attribute table, T#)` states. So the runtime is not serving a cached block; cause "stale
driver state" is disproven.

**And that state is a clear/copy cycle.** The dominant pairs are `CB 48d08900` sampling
`T# 48d1bf80` (578 draws) and `CB 48d1bf80` sampling `T# 48d08900` (542), with `48d31600` and
`48d47680` as further targets: four full-screen quads, one opaque-black vertex colour (`ff000000` at
+16), two vertex streams, forever. The pixel user data is the guest's own: `SH 0x0c..0x0f = 0`,
`0x10..0x13 = 48d1bf80 00a00000 010dc77f 94a00f2e` (T#, 1920x1080, `8_8_8_8`),
`0x18..0x1b = 0 00fff000 01500000 0` (S#) - so `SH 0x0e/0x0f` are zeros the guest itself wrote.

**Register offsets follow the writes, not a remembered map.** The guest writes `0x318..0x31b`, `0x31c`,
`0x31d`, `0x31f`, `0x320..0x322` for the colour block and never `0x0a0`, so this engine uses the
contiguous per-MRT block: `0x318` = `CB_COLOR0_BASE` (the value resolves to a real surface), and
`0x31c` = `00028828`, `0x31d` = `0000014a`. `0x31d`'s low five bits are the tile mode index (10), which
is the open item against the linear RGBA8 layout this runtime writes and reads; the dump labels now
name the offsets as the guest wrote them, and `0x0a0` is printed as the zero it is rather than called
CB_COLOR0_INFO.

**The frame cap hid nothing.** With `P2_FRAME_DUMP=260`, a 34 s run captured 185 frames; frames 0-2,
92-94 and 182-184 all report 0 non-black pixels.

### The hand-off objects, the spin thread, and the load (2026-12-07, eb)

The idle threads are now named by object rather than by stack: `P2_HLE_SYNC`-free `p2_kernel_sync_report()`
prints each sync object with the guest address it lives at and its waits against the releases the runtime
supplied. The four threads parked at `sem_wait` (guest 0x907e29, Bink's async pool) each waited once on
`0x40d26050`, `0x40d26d60`, `0x40d27a70` and `0x40d28780` and were **never posted**; the two event flags
are balanced (6 waits / 5 sets and 1127 / 1126), so the audio and flip paths do release what they wait
for. The workers wait for the guest to start a movie, and it never does.

The thread that looked like a spinner is one, from its own bytes (container offset guest + 0x67f0,
disassembled as x86-64): `call 0x915890; mov $0x186a0,%edi; call 0x914c80; jmp` - a 100 ms loop on import
stub 0x915890. With the stub table at guest 0x914910 and 16 bytes per entry, that stub is index 248, and
`P2_STUB_DUMP` names it `libSceNpWebApi XUjdsSTTZ3U`: a web-API pump polling an unimplemented import,
whose zero answer means "no requests".

The draw set is complete, not a blind spot: the tally counts every draw before the fetch test
(`2900000 tallied, 0 with no vertex fetch`) and finds two vertex streams and one colour dword over seven
minutes. What the guest *is* doing is reading: `P2_RSB_TRACE` shows the bundle header at 0, the directory
at 0x800, then multi-megabyte chunks - 483 reads, 322 MB of 2.3 GB in 60 s (~5.4 MB/s), still reading at
the end. The runtime's read is a direct read into the guest buffer with no sleep and no cap, so that
pacing is the engine's, and a full load needs six to seven minutes at it.

Two instruments carry the late window: `P2_FRAME_SKIP=<flips>` and `P2_GPU_PAINT_AFTER=<flips>`, both on
a `p2_vo_flips()` counter. A 420 s run presented 23,587 flips (~56/s) and captured 40 frames from flip
17,000 on - all black, with the composition's own sample reporting its source surface as holding 0
non-black pixels.

Tile mode: `CB_COLOR0_ATTRIB` (0x31d = `0000014a`) carries index 10 in bits[4:0], a 1D tiled mode in the
GCN `GB_TILE_MODE` table, while this runtime reads and writes linear rows. The display target is settled
as linear by the guest's own registration data - `sceVideoOutSetBufferAttribute` with pitch 7680 =
1920 x 4, and a linear pitch cannot describe a tiled surface; the offscreen surfaces are not settled.

### Measured load progress (2026-12-07, ec)

`[rsb]` lines carry the monotonic clock, so the read phase can be measured instead of sampled: a 420 s run
issues **483 reads totalling 322.0 MB (13.9 % of the 2.3 GB bundle) between t = 97.183 s and t = 97.205 s -
22.2 s at 21.7 reads/s and 14.5 MB/s** - and then no read at all for the remaining 398 s. The final read is
0x4000 bytes at **0x73422000**. Two runs (60 s and 420 s) produce the identical 483 reads, so the stop is
deterministic. A plateau would keep reading and find nothing; this stalls.

The read path is not frame-gated: 483 reads against 24,364 flips (2 %), a median inter-read gap of 7.5 ms
against a 17.2 ms frame, and 22.2 s of read time in 420 s. `read_into` is a direct `pread` with no sleep
and no cap; reads of 1 MB or more are 4.75 s apart by the guest's own pacing, and its 10.3 s gap is
audio-flag polling (docs/MODULES.md).

After the last read the guest reopens `/app0/game_data/main.rsb` for handles 3, 4 and 2 and issues no
further I/O; the two engine pool threads are alive in 1 ms and 10 ms sleeps, the 1 ms one dispatching
through a vtable with an empty queue. So the stall is upstream of I/O: the guest stops asking.

### The loader's own threads (2026-12-07, ed)

`p2_kernel_thread_report()` names every guest thread with the body its entry really runs: the engine
launches workers through one trampoline at 0x4b9a60 whose argument is a `{fn, ctx}` pair, so the created
name is the only distinguishing detail. The bodies are DecompressionThreadProc 0x624b40 (a lock/flag
worker over its context), FinishLoadThreadProc 0x178db0 (walks a global array of name strings, strlen per
entry, looks each up and formats a message at 0x178e96 on failure), HttpTransactionThread 0xc40790, the
AK audio set, BinkAsy1..4, and the 1 ms `recvfrom` and 10 ms loops.

With `[rsb] tid` attribution the readers are two threads calling `sceFiosFHRead` from guest 0x5eebab; the
last file calls are `sceFiosFHOpenSync` for handles 2, 3 and 4 from guest 0x6235ad. A 240 s run shows
483 reads, 322.0 MB, 19.1 s of reading at 16.87 MB/s, final offset 0x73422000, then no file call for the
remaining 220 s. The operation table (256 slots) never exhausted and no Fios call returned an error, so
the silence is the guest's decision, not this layer's.

### Exit criteria for G1, unchanged

The first clear colour, then the first texture, then a frame, with no `VUID-` messages for a minute of menus -
see the section above. Nothing in this pass meets or moves those criteria; it supplies the data they will be
judged against.

### Where texture bytes are missing, measured (2026-12-07, ei)

(eh) left the composition sampling a surface this runtime had painted, and the next step was read as
"decode the T# texels". `P2_GPU_MEMSCAN=1` (new) answers the question under that one by scanning the
memory the guest's GPU work actually uses: every `sceKernelMapDirectMemory` pool
(`src/runtime/modules/libkernel.c`) page by page, plus the guest arena for comparison.

Measured on this dump (`P2_GPU_XFORM=1 P2_GPU_SHADE=1 P2_GPU_MEMSCAN=1`, 70 s):

| region | mapped | pages non-zero |
| --- | --- | --- |
| guest arena `0x40000000..0x41549000` | 21.3 MB | **3,254 / 5,449 (59.72 %)**, first 512 MiB scanned |
| direct pool 0 | 128 MB | 11 / 32,768 (0.03 %) |
| direct pool 3 (the GPU pool) | 2,048 MB | **4 / 512,000 (0.00 %)** at the first composed frame |
| direct pool 3, scanned after ~150 frames | 2,048 MB | 261 / 512,000 (0.05 %) |

The only non-zero dwords in the GPU pool at the first composed frame are a vertex record
(`3f800000 ff000000`); at 0.05 % the pool holds roughly 1 MB, which is what the command buffers and
vertex streams of the frame need and nothing more. The guest heap, by contrast, is over half full.
That is the engine's decompressed resources, not GPU memory.

So the composition's `IMAGE_SAMPLE` reads the colour target its own frame's draws name (the T#
word is that draw's `CB_COLOR0_BASE`, already recorded in (dy)), and the textures those draws would
sample were never written into the pool. Decoding T# texels more carefully cannot change the frame:
the bytes are absent, not mis-addressed. `[shade]` says the same from the other side — 4,147,200
covered pixel centres, 0 with a non-black texel, 0 composed pixels.

The instrument is opt-in (`P2_GPU_MEMSCAN`), costs one pass over the pools, and prints the first
non-zero page with eight dwords, so a later pass can tell "nothing uploaded" from "uploaded somewhere
else" without guessing.

### The submitted stream carries no content (2026-12-07, ej)

The next question after (ei) was where the upload goes. The answer, measured from the guest's own command
buffers rather than from its log: **there is nothing to upload, because the front end submits no content
draws.** The gated run decodes 752 command buffers / 171,060 packets / 14,275 `IT_DRAW_INDEX_AUTO` with
**0 packets that do not resolve to guest memory**, and the opcode histogram holds nothing else that could
hide a batch: `IT_NOP` 78,067, `IT_SET_CONTEXT_REG` 47,837, `IT_DRAW_INDEX_AUTO` 14,275,
`IT_SET_UCONFIG_REG` 14,275, `IT_SET_SH_REG` 10,699, `IT_WRITE_CONST_RAM` 2,256, `IT_EVENT_WRITE_EOP` 734,
`IT_ACQUIRE_MEM` 389.

Every draw is a full-screen pass, and `[xform]` says so per draw: **4 vertex records** (rect list) or
**6** (one quad), with a constant buffer of `0.0078125` or `0.00104167` scale covering 1920x1080. Draws
#1–#5 name `T# = 0` and five different `CB_COLOR0_BASE` targets; #6–#7 are the same shape; from #8 on the
T# is one 1920x1080 colour target that the same frame wrote, and each draw copies it into another
target, ending at the scanned-out buffer. The two instances every draw carries are `ff000000` (z=0) and
`ffffffff` (z=0.5) — the (eh) paint.

So the `IMAGE_SAMPLE` in the composition can only ever read the clear this frame wrote: `[shade]` draw #47
covers 2,073,600 pixel centres, samples 2,073,600, finds **0 non-black texels**, and the surface itself
holds **0 non-black pixels**. A sprite or glyph batch would show up as more than 6 vertices per draw and
as T#s naming newly written 256x256/1024x1024 surfaces; neither appears anywhere in the run. The
emptiness of the pool (5 / 512,000 pages) is therefore downstream of the front end never starting, not
of a broken upload inside `Image::SetImage`.

For the record, the image path those draws would have come after is now read: `Image::SetImage` at vaddr
`0x83d4b2` compares stored width/height/flags/bits with the incoming image and, for a record flagged
optimized (`+0x74`), logs the warning at string `0x96b7f4` and jumps past the create at `0x83d51d`; the
create is `0x83b390`, one texture per tile through the texture manager's vtable (`[rbx+0x10]`, slot
`0x288`), with each handle stored into the tile array at `(%r15,%r14)`.
