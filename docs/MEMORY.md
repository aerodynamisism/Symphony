# Memory

## Why identity matters

The executable is linked at address 0 and its data structures store absolute
guest addresses. A PS4 game hands pointers to the GPU, to `libSceFios2`
completion callbacks and to its own saved data; those pointers must remain valid
when the code resumes after a call into the HLE runtime.

Two ways to satisfy that:

1. **Identity mapping** — the guest arena *is* the address range the program
   headers describe, so a guest pointer is a host pointer. Simple, fast, and it
   matches what a PC port needs. Cost: the arena has to live at a low, fixed
   address, which collides with a PIE host binary; the port binary is built
   non-PIE or the arena is placed with `MAP_FIXED_NOREPLACE` after checking the
   range is free.
2. **Offset mapping** — every access goes through `base + guest_addr`. Cheap in
   code generation, expensive in correctness: the GPU, page protection and any
   pointer the game compares for equality all need the translation too.

This port uses (1). `src/runtime/runtime_memory.c` reserves the arena with
`PROT_NONE` and commits pages as segments are mapped, so a wild write lands as a
signal at a guest address that a report can name.

## Numbers for this title

| Region | vaddr | file bytes | memory bytes |
| --- | --- | --- | --- |
| code + rodata | `0x0` | `0xc02940` | `0xc02940` |
| data + `.bss` | `0x00c04000` | `0x0004e868` | `0x009446d8` |

Arena to reserve: `0x015486d8` (~21.3 MiB), rounded up to a page — 22,319,104
bytes in `out/image.json`. `.bss` alone is ~9.3 MiB; committing it lazily means
the first write to an untouched page costs a page fault, which is what the PS4
does too.

## GPU-visible memory

The GPU sees the same bytes. The port does not keep a VRAM copy of textures and
buffers; it binds guest memory with `VK_EXT_external_memory_host` where the
driver allows it, and keeps frequently-read data in device-local copies
otherwise. This is bbport's conclusion after two memory models, and there is no
reason for a 2D title to repeat that experiment.

Consequences to design for now, not later:

- **Page protection is the readback mechanism.** When the GPU writes to guest
  memory the game later reads, the port must know. Write-tracking at page
  granularity, with a fault buffer, is the model; it must exist before the first
  title that composites UI through a render target.
- **Coherency.** `VK_EXT_external_memory_host` memory is not automatically
  coherent; host writes need flushes or non-coherent-atom-size alignment. Get
  this wrong and textures tear intermittently — the worst kind of bug to chase.
- **Heap growth.** PS4 titles allocate most of the 5 GiB game budget up front.
  Reserving virtual space is free; committing it is not. `P2_DMEM_MB` exists so a
  user can trade memory for stability.

## Save data and the host

Saves live under `user/savedata/CUSA00743/`, in PS4 `sce_save` structure (a
`scesys` header plus `sce_sdmemory` flag) so a save file can be inspected with
the same tooling as any PS4 save. Do not invent a host-native format: users will
want to move saves between this port and a shadPS4 install.
