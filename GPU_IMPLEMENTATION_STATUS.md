# GPU Implementation Status

> **Correction, 2026-12-08 (jw).** The "presents pixels" readings below describe the *software*
> paint stage in `src/runtime/modules/libgnmdriver.c` under its debug gates, not this directory.
> `p2gpu` is a separate static library (`gpu/CMakeLists.txt`) that `p2boot` does **not** link:
> `nm build/src/p2boot` contains no `CommandProcessor` symbol, and the guest's submitted stream
> carries no `IT_COPY_DATA` packet, so the `handleCopyData` handler here never executes. Treat every
> line in this file as a statement about the libgnmdriver software stages unless it names `gpu/`.

## Current State (2026-12-07, (eh))

### Build state

`gpu/` compiles clean again: `cmake --build build` exits 0 with **0 errors and 0 warnings**,
and `ctest` is **4/4**. The module is still not on the boot path (`libgnmdriver.c` records its
own command buffers), so this says nothing about rendered output.

### A presented frame carries pixels (eh)

`P2_GPU_RASTER=1 P2_GPU_SHADE=1 P2_GPU_PAINT_AFTER=150` paints the draws the guest submits. Measured
in one 60 s run: exit 0, 406 command buffers, 92,392 packets, 7,689 draws, **202 flips at 4.1/s,
202 frames written, 101 frames at 2,073,600 non-black pixels**. Two bugs were fixed to get there, both
found in the guest's own data: the GPU address shift drops the `0x7f` mapping tag (`xf_resolve_gcn()`
restores it), and each full-screen draw carries **two instances** whose records are `ff000000` at z=0
and `ffffffff` at z=0.5 — only the first was painted, the black clear. The 4.1 flips/s is the
software paint of the measurement run; the default boot is unchanged at 52.9 flips/s.

The frame is a white rectangle, not the title screen: the pixel program's `IMAGE_SAMPLE` is decoded
(T# at `SH 0x10`, S# at `SH 0x18`) but the surfaces it samples hold the solid vertex colour this
stage painted. Texture decode is the open gap.

Known gap, stated rather than hidden: `SpirvBuilder` appends SPIR-V sections in call order
(capabilities, then types, then the memory model, and an `OpExtInstImport` at first use), which is
not the logical layout the SPIR-V spec requires. Its output is therefore **not validated**, and
the 24 comparison/maths operators added in (ef) carry correct opcodes but have not been executed
by a Vulkan driver. Vendoring shadPS4's frontend/backend (below) is what replaces this builder.

### What Works (M1, M2 Complete)
- ✅ SELF/ELF loading with 25,596 relocations
- ✅ Import plumbing: 514 stubs wired, 270 exports implemented
- ✅ HLE runtime: libc, libkernel, libSceFios2, libScePosix, libSceUserService, libSceSystemService, libScePad, libSceAudioOut
- ✅ Thread management: per-thread TCBs, event flags, semaphores, mutexes
- ✅ Memory management: direct memory mapping, heap with ownership tracking
- ✅ C++ exception handling: .eh_frame registered, personality slots filled
- ✅ Loads all 33 title-screen resource groups (`InterfaceCommon_1080` through `Animations_Common`)
- ✅ 11.4M imports served in 5s test run
- ✅ 54-57 flips/sec; (eh) a presented frame carries 2,073,600 non-black pixels (solid fill, not texture)

### What's Blocking (M3 - GPU)
The `gpu/` module now compiles as a real implementation, but it is **not wired into the boot path**:
`libgnmdriver.c` decodes the guest's packets itself, and no draw is routed through `p2_gpu_submit`.
The game submits command buffers via `sceGnmSubmitAndFlipCommandBuffers`; the runtime retires them
and presents the guest's buffer. (eh) paints the guest's solid draws, so the presented frame is no
longer black; the textures are still the open gap.

The resource load is **not** stalled: (eg) measured 33 loaded groups and the read issuer's object
with `size[+0x3c] = 0` and no error at guest `0x5eeb98`, so 13.92 % is the title screen's working
set and no file request is outstanding. The guest does submit a content pass (39,946 draws in 20 s),
but every draw carries `ff000000` and the composition's colour multiplies take zero scales, so
every sampled target and every presented frame stays black. The engine also never calls
`scePadOpen`, so it has not reached its input state.

### Required for First Frame (M3 Exit Criteria)
From docs/ROADMAP.md and docs/GRAPHICS.md:

1. **PM4 Command Processor** - Decode guest command buffers (PM4 packets)
   - Type-0, Type-2, Type-3 packet handling
   - Register writes (CONFIG, CONTEXT, SH, UCONFIG)
   - Draw packets (IT_DRAW_INDEX_AUTO - 8 per frame)
   - Shader binding (SET_SH_REG for VS/PS)
   - Resource binding (SET_RESOURCES)

2. **GCN Shader Decoder** - Decode 3 shader binaries used by Peggle 2
   - VS: 28 instructions (4 S_BUFFER_LOAD_DWORDX4, 4 V_MUL, 12 V_MAC, 3 EXP)
   - Solid PS: 13 instructions
   - Textured PS: 26 instructions with 1 IMAGE_SAMPLE
   - All carry GCN header 0xBEEB03FF

3. **GCN → SPIR-V Translator** - Translate decoded GCN to SPIR-V
   - SMRD/SOP1/SOPP/SOPC/VOP1/VOPC/VOP2/VOP3/MIMG/EXP/VINTRP
   - Handle SGPR/VGPR mapping
   - Handle constant buffer loads
   - Handle texture sampling (IMAGE_SAMPLE)

4. **Vulkan Renderer** - Execute draws on GPU
   - Pipeline creation/caching
   - Descriptor set management
   - Vertex buffer binding
   - Render target management
   - Presentation

5. **Resource Management** - Textures, buffers, samplers
   - GCN resource descriptor parsing
   - Format conversion (BC1/BC3/RGBA8/etc.)
   - Tiling mode handling (linear vs tiled)
   - Guest GPU address → host memory mapping

6. **Memory Model** - In-place guest memory access (bbport style)
   - Direct memory pool resolution
   - Heap GPU address resolution
   - 256-byte unit addressing for color targets

### Resource Loading Stall (Blocking M3 Progress)
From docs/BOOTLOG.md (ee):
- 483 reads, 322 MB of 2.3 GB (13.92%) in 15.4s
- Then **no file calls for remaining 398s**
- Decompression context: empty queue (flag=0, stop=0)
- Only opens `/app0/game_data/main.rsb` (6 opens, 1 GetSize)
- Next resource groups never requested: InterfaceCommon, Fonts, TitleScreen, GameObjects, BOARD

### Missing Modules for Playable (M4, M5, M6)
| Module | Priority | Status |
|--------|----------|--------|
| libSceNpWebApi | P2 | Called (web-API pump), returns 0 |
| libSceAppContent | P2 | done (ks): initialize, app params from param.sfo, add-on inventory from DLC/ (5 entries, Installed) |
| libSceSaveData | P1 | Save slots, not implemented |
| libSceNet | P3 | RakNet needs real sockets |
| libSceSsl | P3 | HTTPS for NP, not implemented |
| libSceHttp | P3 | REST calls, not implemented |
| libSceNpTrophy | P2 | Trophy data in sce_sys/, not implemented |
| libSceNpMatching2 | P2 | Matchmaking, not implemented |
| libSceCommonDialog | P2 | Message dialogs, not implemented |
| libSceMsgDialog | P2 | Error dialogs, not implemented |
| libSceErrorDialog | P2 | Fatal errors, not implemented |

## Effort Estimate

| Component | Lines of Code | Weeks |
|-----------|---------------|-------|
| PM4 Command Processor | ~2,000 | 2 |
| GCN Decoder | ~3,000 | 2 |
| SPIR-V Translator | ~4,000 | 3 |
| Vulkan Renderer | ~3,000 | 2 |
| Resource Management | ~2,000 | 1 |
| Integration & Testing | ~2,000 | 2 |
| **GPU Module Total** | **~16,000** | **~13 weeks** |
| Resource Loading Fix | ~500 | 1 |
| Missing Modules (M4-M6) | ~8,000 | 8 |
| **Total to Playable** | **~24,000** | **~22 weeks** |

## Recommended Approach

Per AGENTS.md: "Do not rewrite `gpu/` from scratch. It is planned as a vendored derivative of shadPS4's video core (as bbport did)."

1. **Vendor shadPS4's video_core** (GPL-2.0):
   - `src/video_core/command_processor/*` - PM4 decode
   - `src/video_core/gcn/*` - GCN decode
   - `src/video_core/shader/frontend/*` - GCN→SPIR-V
   - `src/video_core/renderer/*` - Vulkan renderer
   - `src/video_core/memory/*` - Memory model

2. **Adapt for this port**:
   - Replace shadPS4's copy-and-sync memory model with bbport's in-place guest memory view
   - Remove emulator settings, upscalers, frame generation
   - Simplify for 2D title (no compute, tessellation, geometry shaders)
   - Record all changes in `gpu/VENDOR.txt`

3. **Integration**:
   - Hook into existing `libgnmdriver.c` submission path
   - Replace `p2_gpu_submit` stub with real implementation
   - Use existing `p2_direct_resolve`/`p2_heap_resolve_gpu` for GPU address resolution

## Next Immediate Steps

1. **Clone shadPS4** and examine video_core structure
2. **Create vendor script** to copy relevant files
3. **Adapt memory model** to use existing direct memory/heap resolvers
4. **Implement minimal pipeline** for Peggle 2's 3 shaders
5. **Test with P2_GPU_XFORM=1 P2_GPU_RASTER=1** gates for validation
6. **Decode the guest's textures** - the composition now samples a surface the solid stage filled.
   The pixel program's `IMAGE_SAMPLE` names a `8_8_8_8`, 1920x1080 T# at `SH 0x10`; decode those
   texels instead of the solid fill, then re-measure the non-black count per frame.
7. **Implement missing modules** in priority order

## Build Commands
```bash
# Current (skeleton)
cmake --build build
./build/src/p2boot CUSA00743 --timeout 5

# With GPU debug gates
P2_GPU_XFORM=1 P2_GPU_RASTER=1 ./build/src/p2boot CUSA00743 --timeout 12
P2_GPU_DUMP=1 ./build/src/p2boot CUSA00743 --timeout 12
python3 tools/gpu_dump.py out/dcb out/shaders
```
