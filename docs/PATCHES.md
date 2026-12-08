# Patches

Patches change the game's own code or data before it runs. This port keeps the
shadPS4 XML format so community patch files work unchanged, and applies them
offline — into the prepared image — so nothing is patched at run time and a
patched build behaves identically on every launch.

## Format

`patches/CUSA00743.xml` is the template. The parts that matter:

```xml
<Patches>
  <TitleID>CUSA00743</TitleID>
  <Metadata Title="Peggle 2" TitleID="CUSA00743" Version="01.00"
            Name="60 FPS" AppElf="eboot.bin" AppVer="01.00">
    <PatchList>
      <Line Type="bytes" Address="0x0" Value="00"/>
    </PatchList>
  </Metadata>
</Patches>
```

| Element | Rule |
| --- | --- |
| `TitleID` | must match `sce_sys/param.sfo` |
| `AppVer` | must match `APP_VER` (this dump: `01.00`) |
| `AppElf` | the binary the set applies to (`eboot.bin`) |
| `PatchList` / `CheatList` | sets; only those named on the command line are applied, in order |
| `Line@Type` | `bytes`, `byte`, `bytes16/32/64`, `float32/64`, `utf8` |
| `Line@Address` | guest address; the port maps it through the program headers (do not assume shadPS4's `-0x400000` rule — it is only correct for executables linked at `0x400000`) |

Pattern-scan types (`mask`, `mask_jump32`) and `utf16` are rejected with a clear
error rather than silently doing nothing.

## Applying

```bash
python3 scripts/patches.py patches/CUSA00743.xml --game CUSA00743 --set "60 FPS"
```

`scripts/patches.py` is **planned** (phase M2). Its contract:

1. Read and validate the XML against `param.sfo`.
2. Refuse a line that falls outside a file-backed `PT_LOAD` range, overlaps
   another line, or targets a relocation.
3. Write the modified copy of `eboot.bin` into `out/` — never into the user's dump.
4. Emit `out/patch_report.txt` with address, guest address, file offset, old and
   new bytes for every write, plus the set names applied.

## What may be shipped

- A patch set may be committed only when it was tested on a real dump and its
  effect is described in one sentence in the XML `Name` and in the PR.
- Addresses must not be invented. A set with a placeholder address and
  `isEnabled="false"` is a template; one with a guessed address is a trap.
- No patch may turn the port into a distribution channel: a set that unlocks
  paid DLC, or bypasses a licence check, does not belong in this repository.
