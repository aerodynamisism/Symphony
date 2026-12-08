# LibAtrac9 (vendored)

Upstream: <https://github.com/shadps4-emu/ext-LibAtrac9> (fork of
<https://github.com/Thealexbarney/LibAtrac9>), C sources under `C/src`.

Licence: MIT, Copyright (c) 2018 Alex Barney. `LICENSE` is the upstream file,
unmodified.

Why it is here: `libSceAjm` is the ATRAC9 decode path this title drives 16,488
times per 40 s run (`sceAjmBatchJobRunSplitBufferRa`), and this runtime had no
decoder. The AJM job semantics were ported from Ryty
(`third_party/refs/Ryty`, GPL-2.0), whose
`core/libs/prx/libSceAjm.native/src/Ajm.cpp` implements the same API on top of
this library; `docs/MODULES.md` and `docs/BOOTLOG.md` record what was ported
and how it was measured. Only the decoder itself is used here, unmodified,
through its C API (`Atrac9GetHandle`, `Atrac9InitDecoder`, `Atrac9Decode*`,
`Atrac9GetCodecInfo`).

## Local changes

Two guards, made after a host SIGSEGV inside `ApplyBandExtension` on a frame whose band count puts
`QuantizationUnitCount` above 20 while band extension is enabled (`BexGroupInfo` only addresses units
13..20):

- `unpack.c`: the `BexGroupInfo[...]` index for the extension band count is bounds-checked, and an
  out-of-table unit returns `ERR_UNPACK_BAND_PARAMS_INVALID` (the frame is invalid data).
- `band_extension.c`: the same index is bounds-checked before the table is read; a block that reaches
  the fixed path with an out-of-table unit gets no band extension.

Nothing else in the library was modified, and both edits carry a `Local change (Symphony)` comment.
