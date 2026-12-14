# Game files

Everything in this file was measured on the dump in this folder with
`python3 tools/gameinfo.py Game/CUSA00743`. Re-run it rather than trusting the
numbers after a dump changes.

## Layout

`Game/` holds the user's own data: the base dump under `CUSA00743/`, and its add-ons under
`DLC/CUSA00743/`. The runtime takes the **game folder** as its argument, so every path below is
relative to that folder. `Game/` is tracked as a folder with only `Game/README.md` in it;
`.gitignore` ignores everything else inside it, so no dump content is committed.

```text
Game/
├── README.md                     the only tracked file; explains the folder rule
├── CUSA00743/                    the base dump, 34 files, ~2.2 GiB
│   ├── eboot.bin                 13,600,101 bytes — SELF container around an ELF64
│   ├── sce_discmap.plt            3,288,792 bytes — disc map of the package
│   ├── game_data/
│   │   ├── main.rsb            2,313,433,088 bytes — the whole game as one PopCap RSB
│   │   ├── icon0.png              39,733 bytes
│   │   └── mp_session_image.jpg  152,543 bytes
│   ├── sce_module/               the two system modules the executable imports
│   │   ├── libc.prx              914,610 bytes
│   │   └── libSceFios2.prx       369,929 bytes
│   └── sce_sys/                  param.sfo, trophy/, digests, icons, playgo files
└── DLC/
    └── CUSA00743/                one folder per add-on, named by its entitlement label
        ├── P2BJORNCUST01DLC/
        ├── P2JIMMYCUST01DLC/
        ├── P2JIMMYCUST02DLC/
        ├── PEGGLE02FAIRYDLC/
        └── PEGGLE02JIMMYDLC/
```

Total game folder: ~2.2 GiB, of which 96% is `game_data/main.rsb`. The add-on tree is 2.4 MB in
all (see [DLC](#dlc) below).

Two rules follow from this layout, and both are load-bearing:

- The **game folder name is not the title id.** `tools/gameinfo.py` and the runtime take the
  folder as given and read `TITLE_ID` from `<game>/sce_sys/param.sfo`; the add-on tree is found
  under that id, not under the folder's name. Rename the folder and the add-ons are still found.
- The **add-on root is a sibling of the game folder**, named `DLC`. So
  `Game/DLC/CUSA00743/<label>/` is found from `Game/CUSA00743/` by taking the parent, not by
  walking up to the repository root.

## param.sfo

| Field | Value |
| --- | --- |
| `TITLE` | Peggle 2 |
| `TITLE_ID` | CUSA00743 |
| `CONTENT_ID` | EP0006-CUSA00743_00-EAPOPCAPPEGGLE02 |
| `CATEGORY` | `gd` (application) |
| `APP_VER` | 01.00 |
| `VERSION` | 01.01 |
| `SYSTEM_VER` | 0x01700000 (firmware 1.70 SDK field) |

`APP_VER` is what a patch file's `AppVer` must match. `VERSION` is the
application version shown by the system; it is already 01.01, so this dump is not
the 1.00 base build even though `APP_VER` says 01.00 — worth remembering before
blaming the port for a bug that a differently updated dump does not have.

## eboot.bin

| Property | Value |
| --- | --- |
| Container | SELF, magic `0x1D3D154F`, version 0, mode 1, attr `0x12`, key type `0x101` |
| Container header | 1024 bytes, metadata 976 bytes |
| Entries | 8, each 32 bytes (properties, offset, file size, memory size) |
| Inner ELF | starts at `0x120` (32-byte header + 8 × 32-byte entries) |
| ELF | ELF64 little-endian, `e_machine` 0x3e (x86-64), `ET_EXEC` |
| Entry point | `0x364510` |
| Program headers | 10 |

Segments that matter:

| Type | Offset | Vaddr | File size | Mem size | Flags |
| --- | --- | --- | --- | --- | --- |
| LOAD | `0x00004000` | `0x00000000` | `0xc02940` | `0xc02940` | r-x |
| LOAD | `0x00c08000` | `0x00c04000` | `0x0004e868` | `0x009446d8` | rw- |

Guest span to reserve: `0x015486d8` (about 21.3 MiB, page-aligned to 22,319,104
bytes by `scripts/prepare.py`), of which ~9.3 MiB is `.bss`. A `PT_TLS` header is
present but empty; `PT_DYNAMIC` sits at offset `0xcf5c98`.

### Container layout

The program headers of a SELF describe sizes and permissions, not positions:
`p_offset` is not the offset of a segment's data in the container. The layout
that holds is

```text
file_offset = guest_vaddr + image_base      image_base = 0x67f0
```

`image_base` is derived, not guessed. A SELF entry carries the index of the
program header it belongs to in its properties word, and a data-bearing entry
carries exactly that header's file size — the rule the reference loader uses
(bbport `scripts/prepare.py`):

```text
index = (props >> 20) & 0xfff        has_data = props & 0x800
entry 1: props 0x2804 → index 0, has_data, offset 0x67f0, size 0xc02940
         PT_LOAD 0: p_filesz 0xc02940   ← the entry that defines guest 0
entry 3: props 0x102804 → index 1, offset 0xc093b0, size 0x4e868  (LOAD 1)
entry 5: props 0x702804 → index 7, offset 0xc58120, size 0x9fe28  (dynlib data)
```

The entries without `has_data` (0x110004, 0x310004, …) are metadata blocks, not
segment content, and are skipped.

Three independent measurements agree with `0x67f0`:

1. **The entry decodes.** `e_entry = 0x364510` is file `0x36ad00`, a textbook
   prologue: `push rbp; mov rbp,rsp; push r15; push r14; push rbx; push rax;
   mov rsi,r15; mov rdi,rbx; mov r14d,(rbx); call …`.
2. **The GOT matches the image's own dynamic table.** Stub 0 at guest
   `0x914910` is `jmp *0x33cf42(%rip)`, slot guest `0xc51858`;
   `DT_SCE_JMPREL[0].r_offset` is `0xc51858`, and `DT_SCE_PLTGOT` is
   `0xc51840` — the header of that same table.
3. **Calls land on stubs.** The entry's first call targets guest `0x915350`; the
   stub block is `0x914910..0x916920` at 16 bytes per stub, and `0x915350` is
   stub 164 — exactly the index the run reports.

Bases taken from `p_offset` (`0x7d0`, `0x4000`, `0`) put `e_entry`
mid-instruction and contradict all three, so they are wrong. `scripts/prepare.py`
writes the derived base into `out/image.json` as `image_base`.

The rule describes **`eboot.bin`**, the container. The image that
`scripts/prepare.py` writes beside it, `work/game_image.bin`, is flat: each
`PT_LOAD` is copied to `dst = vaddr`, so in that file **`file_offset ==
guest_vaddr`** and no base applies. (Measured in (az): guest `0x82af4a` is at
file `0x82af4a` of `work/game_image.bin` and at `0x83173a` of `eboot.bin`.)
`image_base` in `out/image.json` is the source-container offset of guest 0, not
an offset into the image.

### The entry point

`e_entry = 0x364510` is the entry, and the contract it is called with is the
reference loader's (bbport, `src/probe.c`):

```c
struct params { uint64_t argc; const char *argv[2]; };
struct params params = { 1, { "/app0/eboot.bin", NULL } };
entry(&params, exit_callback);        /* rdi = params, rsi = exit */
```

The call happens on a fresh 8 MiB guest stack with `FS` pointing at a guest TCB.
The prologue reads `argc` from `(%rdi)` as its fourth instruction
(`mov r14d,(rbx)` with `rbx = rdi`), which is why the params block has to exist at
all. With that contract the entry runs: it calls its first imports and then walks
its `.init_array` chain. See [BOOTLOG.md](BOOTLOG.md).

### Image placement

The executable owns guest address 0 — its first bytes are code and a
`.init_array` runner sits at guest `0x20` — so it cannot be identity-mapped on
Linux, where `vm.mmap_min_addr` (64 KiB here) forbids mapping page 0. The loader
instead places the image at a bias (`0x40000000`) and applies the RELA
relocations the executable carries (23,995 `R_X86_64_RELATIVE`, 1,581
`R_X86_64_64`, 20 `GLOB_DAT`, 514 `JUMP_SLOT`), which is what a loader would do
for any non-zero base. Every guest address in a trace is `host - bias`.

## Assets: main.rsb

| Property | Value |
| --- | --- |
| Magic | `31 62 73 72` — `"rsb1"` written so a little-endian reader sees the tag |
| Version | 4 |
| Size | 2,313,433,088 bytes (2.15 GiB) |
| Header | `0xa7000` bytes — exactly what the engine reads (`0x800`, then `0xa6800`) |
| Groups | 493 records of 204 bytes at `0x7a3b0`; group 492 = `__MANIFESTGROUP__` at `0x8981a000`, 6,459,392 bytes |
| Names | 747 in the header (493 paths at `0x70`, 254 id-tagged at `0x300fc`), UTF-32LE; 16 name `.rton` |
| Name pool | A packed trie: each 32-bit node is a character in the low byte with a child link in the high 24 bits. Plain-text scans of it prove nothing. |
| Manifest name | `PROPERTI` + stored suffix `ESOURCES.RTON` at header `0x26438` — the archive **does** name `properties\resources.rton`, uppercase, backslash separator |
| Group tables | 493 × 152 bytes at `0x92c8c` (name[128], size at +0x80, flag at +0x88) and 493 × 204 bytes at `0x7a3b0` (offset at +0x80, size at +0x84) |
| `__MANIFESTGROUP__` | group 492, file offset `0x8981a000`, size `0x629000`; payload is an `rsgp` container whose `+0x1000` is an `RTON` document listing the game's resources |

The executable opens exactly one data file:

```text
/app0/game_data/main.rsb        ResourceManager::Init: RSB Initialization failed
/app0/game_data/mp_session_image.jpg
```

Consequences for the port:

- **Fios2 has to be a real file API, not a virtual tree.** The game seeks inside
  a 2.15 GiB file; offsets exceed 32 bits. Any layer that reads the whole thing
  into memory (a mistake an emulator's RAM-disk makes easy) costs 2.15 GiB of
  address space for nothing.
- **The group table is the loading model.** `"RSB Error: Could not load group
  '%s'."` shows the resource manager loads named groups lazily. When a frame
  stalls on I/O, this is why; the trace belongs in `P2_RSB_TRACE`.
- **Decoding RSB is optional and belongs in `tools/`, not the runtime.** It helps
  (name → asset mapping, extracting a texture to check a format), but the port
  must first work with the bundle served unchanged, exactly as the game expects.

## DLC

`Game/DLC/CUSA00743/` holds five add-on folders. Each one is a normal add-on dump: only
`sce_sys/`, no game data. The folder name is the entitlement label, and it is also the tail of that
add-on's `CONTENT_ID`.

| Folder | `CONTENT_ID` | `TITLE` | Files | Size |
| --- | --- | --- | ---: | ---: |
| `P2BJORNCUST01DLC` | `EP0006-CUSA00743_00-P2BJORNCUST01DLC` | Eerie Attire Costume Pack | 11 | 468 KiB |
| `P2JIMMYCUST01DLC` | `EP0006-CUSA00743_00-P2JIMMYCUST01DLC` | Doom and Bloom Costume Pack | 11 | 488 KiB |
| `P2JIMMYCUST02DLC` | `EP0006-CUSA00743_00-P2JIMMYCUST02DLC` | Shiver Me Timbers Costume Pack | 11 | 468 KiB |
| `PEGGLE02FAIRYDLC` | `EP0006-CUSA00743_00-PEGGLE02FAIRYDLC` | Windy the Fairy Master Pack | 11 | 441 KiB |
| `PEGGLE02JIMMYDLC` | `EP0006-CUSA00743_00-PEGGLE02JIMMYDLC` | Jimmy Lightning Master Pack | 11 | 503 KiB |

Measured with a `param.sfo` read on 2026-12-10 ((cy)); 55 files and 2.4 MB in total.

Every folder has the same 11 files, all under `sce_sys/`:

```text
sce_sys/param.sfo            the add-on's own fields: CATEGORY `ac`, CONTENT_ID, TITLE, version
sce_sys/icon0.png            its 512x512 icon
sce_sys/metas, license.dat, psreserved.dat, license.info, image_key,
digests, entry_keys, entry_names, general_digests
                             licence and integrity files of an installed add-on
```

What this means for the port:

- **`CATEGORY` is `ac`, not `gd`.** An add-on is not an application: it has no `eboot.bin`, no
  `sce_module/` and no `game_data/`. Nothing in it can be executed, so nothing has to be mounted
  for the platform side to work.
- **The packs' content is in the base `main.rsb`,** not in these folders. The five folders only
  prove entitlement: they tell the game which packs it may show. That is why a missing add-on must
  not stop the boot, and why the resources for a pack that *is* present are still read from
  `game_data/main.rsb`.
- **The label is the join key.** `P2BJORNCUST01DLC` (a costume pack) and `P2JIMMYCUST01DLC` are two
  different packs for the same character; the game asks for them by label, so the folder name is the
  name the port reports. Do not assume a suffix: `P2…CUSTnnDLC` is a costume pack,
  `PEGGLE02…DLC` is a master (level) pack.

How the runtime finds them: `libSceAppContent` builds the list from
`<parent of the game folder>/DLC/<TITLE_ID>/<label>/sce_sys/param.sfo`
(`src/runtime/modules/libappcontent.c`). The title id is the base dump's own `TITLE_ID`, so the tree
is found even when the game folder itself carries another name ((mb)). A folder with no readable
`sce_sys/param.sfo` is not installed content and is skipped, so a partial add-on tree is not an
error.

## The RSB directory, as measured (2026-12-05 (q))

`main.rsb` is 2,313,433,088 bytes (`0x89e43000`), magic `1bsr`, and it is the only
game-data file on the disc: `game_data/` holds `icon0.png`, `main.rsb` and
`mp_session_image.jpg`, and `sce_sys/playgo-manifest.xml` declares one chunk
(`chunk_count="1"`, `initial_chunk_count="1"`), so nothing is streamed in from
elsewhere. The community RSB layout matches this file field for field:

| Header word | Value here | Meaning |
| --- | --- | --- |
| `0x00` | `1bsr` | magic |
| `0x04` | 4 | version |
| `0x0c` | `0x8d0000` | file data offset |
| `0x14` | `0x70` | directory 0 offset |
| `0x28` | 493 | directory 0 entries (file names, UTF-32 + id) |
| `0x2c` | `0x7a3b0` | group table offset |
| `0x34`/`0x38`/`0x3c` | 254 / `0x300fc` / 1156 | directory 1: count, offset, record size |
| `0x40`/`0x44` | `0x27bc` / `0x77bf4` | directory 2: length, offset |
| `0x48` | 493 | group records |
| `0x4c`/`0x50` | `0x92c8c` / 152 | directory 4: offset, record size |
| `0x54`/`0x58`/`0x5c` | 431 / `0xa5144` / 16 | directory 5: count, offset, record size |
| `0x60` | `0xa7000` | total header + directories |

The group table parses cleanly as 493 records of 204 bytes at `0x7a3b0`: a
128-byte ASCII name, a data offset, a data length and an id. The record with id 492
is `__MANIFESTGROUP__` at `0x8981a000`, 6,459,392 bytes — it is the group whose name
table carries `properties\resources.rton` among its sub-files.

There is no `PROPERTIES\RESOURCES.RTON` entry in directory 0 (the only `PROPERTIES`
name there is `PROPERTIES\CHARACTERS.CFG`, at `0x2a704`), and none in the ASCII
names of directories 1 and 4 either. So the file is reachable only through a group,
and the engine never reads one: after `FHOpen` plus `FHRead 0x800` and
`FHRead 0xa6800` (the whole `0xa7000` header + directory, full length both times) it
issues no further I/O at all, asks Fios for the loose path instead
(`sceFiosFileGetSizeSync("/app0/game_data/properties/resources.rton")`, which is
answered -1 because no such file exists on the disc), and calls
`OrbisAppDriver::DoExit()`.

## What is not here

- No update PKG beyond what is already applied to this dump.
- No `dvdroot_ps4/` tree: the game data is the RSB, not loose files.
- No shader cache, no `sce_sys/param.sfo` from an add-on that the base game
  would need to boot.


## Index structures the engine builds in memory (measured)

The archive's header tables are documented above. What the engine builds from them at mount time is
a separate, fixed layout, and these are the offsets it reads (measured on the live process, not
inferred):

- `0x40d1d5a8` holds the `ResStreamsManager`. `+0x8f0` holds the **index object**.
- Index object: `+0x20` = the parsed header (a copy of the archive's `0xa7000` header; fields
  `+0x10/+0x14/+0x6c` are `0x2ada0/0x70/0xa7000`, identical to the file), `+0x30` = the **name view**
  `{u64 base, u32 units}` (`base = header+0x70`, `units = 0xab68`), `+0x50` a second view set from
  header `+0x20/+0x24`, `+0x78` = the **group table** (493 records of 200 bytes).
- Group record (200 bytes): `+0x30` = that group's own name view `{base, units}`, `+0x38` its unit
  count, `+0x48` = its package object, `+0x58` = its layout object, `+0x90` = its package index
  (`0xffffffff` = unassigned).
- Name-trie entry: the walk returns a pointer to the u32 **after** the terminating node. For
  `properties\resources.rton` that value is `0x1ec` = 492 (the group index); in a group's own trie
  the entry is `{u32 valid (0), u32 offset inside the group, u32 size}` (`0x404825e8`/`0x40482606`).
- `0x40482510` = "locate resource in group": walks `record+0x30` for the name, then computes
  `offset = *(package+0x94) + entry[4] + *(u64*)(*(layout+0x50) + (*(u32*)(record+0x90) << 4))` and
  `size = entry[8]`. It returns false if the walk fails or `entry[0] != 0`.


## Correction: the in-memory group record layout (measured 2026-12-05, entry (u) in BOOTLOG)

The section above described the record from `0x40482510`'s field reads and got three labels wrong.
The engine builds these records in `LoadResStreamPackage` (`0x4047fe70`) from **two** header tables:
493 entries of 152 bytes at `header + 0x92c8c` (stride from `+0x50`) parsed into 104-byte name-list
records, and 493 entries of 204 bytes at `header + 0x7a3b0` (stride from `+0x30`) parsed into the
200-byte group records stored at `index object + 0x78`.

Group record, 200 bytes (measured, group 492):

| Offset | Holds | Group 492 |
| --- | --- | --- |
| `+0x00` | name `std::string` (ptr/size/SSO) | `__MANIFESTGROUP__` |
| `+0x30` | its own name view `{u64 base, u32 units}` | `0, 0` until the group is opened |
| `+0x40` | the header entry's `+0x88` field | `0x1ec` |
| `+0x48` | pointer to its 104-byte name-list record | set |
| `+0x50` | archive offset of the group payload | `0x8981a000` |
| `+0x54` | payload size | `0x629000` |
| `+0x58` | pointer to its 204-byte header entry | set |
| `+0x90` | package index, `0xffffffff` = not opened | `0xffffffff` |
| `+0x98` | package object pointer | `0` |
| `+0xa0` | the header entry's `+0xc4` field | `0` |

The 204-byte header entry for group 492 (at `header + 0x7a3b0 + 492 * 0xcc`): name
`__MANIFESTGROUP__`, `+0x80` offset `0x8981a000`, `+0x84` size `0x629000`, `+0x88` `0x1ec`.

**Superseded (2026-12-05 (v)): that code does run.** Once the port answers `sceFiosFHSeek(fh, offset,
whence)` correctly, the group load seeks to `0x8981a000`, reads `0x629000` bytes and the package open
fills `record+0x90 = 0` and `record+0x98 = package` and assigns the name view from the package's own
pool, so the record's `+0x30` view is populated and the manifest is parsed out of the archive. The
paragraph below records the code shape that was measured before that I/O existed.

The name view is assigned by the package-open path `0x4048308c` / `0x40483250`: it takes a package
object from `layout + 0x50` (16-byte entries, indexed by the record's package index), sets
`record+0x98` to it, then `record->view = {package + package[0x4c], package[0x48] >> 2}` and
`record+0x90 = index`. In the run recorded in `BOOTLOG.md` (v) that code is reached and the payload is
read: `sceFiosFHSeek(fh 1, 0x8981a000, 0)` then a `0x629000`-byte read on the same handle.

## Last confirmed by a run

2026-12-05 (ae): a run still resolves `properties\resources.rton` through this `main.rsb` — group index
492 (`__MANIFESTGROUP__`), payload offset `0x8981a000`, size `0x629000`, read on fh 1 by the guest's own
`sceFiosFHSeek`/`sceFiosFHRead` — and then opens a display port instead of faulting. The archive numbers
above are unchanged by that run.
