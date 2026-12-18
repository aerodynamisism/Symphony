# Blocker → reference matrix

Every pass consults **every** checkout in `third_party/refs/`, not just the reference named in the
prompt, before working a blocker. This file is where that sweep is recorded, so the next pass starts
from evidence instead of repeating the search.

## The rule (enforced)

1. Before a blocker is worked, run the sweep for it:
   `python3 tools/ref_search.py '<pattern>'` (add `--max`, `--repo`, `--case` as needed).
2. Search **synonyms**, not one spelling: `ajm_mp3.cpp` is not found by `mp3` in every checkout, and
   `SaveDataDialog` is spelled `Dialog.cpp` in Kyty. A pattern that returns zero everywhere is only
   evidence after a second, differently-worded sweep.
3. Record the result in the "Sweeps" section below: the pattern, the date, the hits, and every
   repository that reported `NOT COVERED`. A recorded miss is a finding — it stops a pass from
   looking for an implementation that does not exist upstream.
4. When a reference is *used*, name the file and line in the BOOTLOG entry for that pass, and follow
   `docs/REFERENCES.md` for licence and attribution. A GPL reference is read for behaviour; code is
   only copied where the licence permits and the header travels with it.

## Current blockers

State: **copy** = take the code (licence-compatible), **adapt** = reimplement its behaviour here,
**read** = structure/behaviour only, **none** = no upstream covers it.

| # | Blocker | Reference evidence (path in its checkout) | State |
| --- | --- | --- | --- |
| B1 | Front-end screen dispatch: the per-screen handler table at `[router+0x30]` **is** built by guest code (`0x40806af0` from the app at `0x402faaa3`, 8 slots), but every slot is copied from a screen definition whose handler vector is `{0,0,0}` and nothing ever calls an AddHandler for them, so no controller is routed | `PopCapFramework/source/SexyAppFramework/SexyAppBase.cpp` (engine message plumbing); no `ScreenRouter` source in the public framework (0 hits for `ScreenRouter`) — the PS4 router wrapper is not public | read |
| B1 | as above, for a working PS4 front-end dispatch in another title | `resogun-recomp/src/runtime.h`, `resogun-recomp/gpu/resogun_gpu.h` | read |
| B2 | Title phase gate: `MultiplayerModeStateModel`'s state dword at `[ctl+0x68]` is 0, so `0x403353a0` returns and the title scene `0x403520e0` is never built; its completion `0x40352410` is the only writer of the phase `+0x1c` the app polls (`0x40352514`), and the mode writers are `0x4033593a`/`0x40335a26`. (The old name `0x40353900` is another class's slot; (ko) supersedes it.) | none: game-specific; the `ProcessDeferredMessage` hit below is the *engine's* deque, not this path | none |
| B3 | Parked delegate queue `driver+0x140` (dead end per BOOTLOG (kj)) | `PopCapFramework/source/SexyAppFramework/SexyAppBase.cpp:4145` `ProcessDeferredMessages` walks `mDeferredMessages`, a `std::deque<MSG>` (front/pop_front) — not a `std::vector<0x30-byte delegate>`, so the framework proves our queue is *not* the engine's deferred-message list | read (falsification) |
| B4 | **implemented 2026-12-07 (ko)**: `libSceSaveDataDialog` on the frame-tail pump: `sceSaveDataDialogUpdateStatus` (`KK3Bdg1RWK0`), `...GetResult` (`yEiJ-qqr6Cg`), `...Terminate` (`YuH2FA7azqQ`) plus Initialize/Open/Close and `sceCommonDialogInitialize`; pinned by `tests/test_savedatadialog.c` (the common initializer is guest-called once per run, guest `0x39dc9c`; the six save-data exports are unit-tested only, because the pump that calls them is dormant) | **`ChonkyStation4/ChonkyStation4/OS/Libraries/SceSaveDataDialog/SceSaveDataDialog.cpp`**: all seven exports with NIDs (`s9e3+YpRnzw` Initialize, `4tPhsP6FpDI` Open, `ERKzksauAJA` GetStatus, `fH46Lag88XY` Close) and the status model 0 NONE → 1 INITIALIZED → 2 RUNNING → 3 FINISHED, where `UpdateStatus` returns the previous status and advances 2 → 3, and `GetResult` returns `NOT_FINISHED` unless the status is 3; `shadPS4/src/core/libraries/save_data/dialog/savedatadialog.cpp`; `Ryty/.../libSceSaveDataDialog/Export.cpp`; resogun-recomp `tests/test_services.c:139` (result layout, mode at +52) | adapt |
| B5 | Message types 5, 0xe, 0x12, 0x1f, 0x1c accepted by `0x40351370` but never delivered | `PopCapFramework` message loop (type vocabulary); no PS4 router source to confirm the delivery path | read |
| B6 | GPU: the frame is the guest's own black; the texture sample holds the painted vertex colour | **`orbital-qemu/hw/ps4/liverpool/gca/gcn_translator.cpp`** (GCN → SPIR-V via `SpvBuilder`, with `gcn_disasm.c`/`gcn_analyzer.c`); `ChonkyStation4/.../SceComposite/SceComposite.cpp` (compositor DCB the title submits); `shadPS4/src/core/libraries/gnmdriver/gnmdriver.cpp` (+ `texture_cache/`); `opengnm/tests/test_api.c`; `vulkan-ps4/src/vk_ps4_device.c`; `resogun-recomp/gpu/resogun_gpu.h` | read / vendor |
| B7 | MP3 undecoded; PCM never compared to a reference | `shadPS4/src/core/libraries/ajm/ajm_mp3.cpp` and `ajm_at9.h`; `Ryty/core/libs/prx/libSceAudiodec/src/Codecs.cpp`; `Kyty/source/emulator/src/Audio.cpp` | adapt |
| B9 | GPU: the composite ping-pong copies carry a vertex count that is not theirs (`3221321984`, the next packet's header), and their own four-record window holds no UV attribute, so the port cannot name their quad | `shadPS4/src/video_core/renderer_vulkan/vk_rasterizer.cpp:164` (`EliminateFastClear`, for the clear route this pass measured and closed); `amdgpu/regs_color.h:168` (fast-clear bit); no checkout decides what a copy with no records paints - `tools/ref_search.py 'page draw whole texture uv 0 1 stretch'` reports NOT COVERED by all 20 | none (port-local rule, graded by a run) |
| B8 | Imports still answered 0: `Np*`, AppContent, Net/Ssl/Http, `recvfrom` — `sceSystemServiceReceiveEvent` (194) and `NpCheckCallback` (196) are now named from the reference NID tables | none for `NpCheckCallback` and `AppContent` behaviour (only their NIDs are named); Pad is covered by `bbport/src/runtime_pad.c`, `resogun-recomp/src/runtime_pad.c`, `Ryty/core/libs/prx/libScePad/Export.cpp`, `shadPS4/src/core/libraries/pad/pad.h`, `GPCS4/GPCS4/SceModules/ScePad/sce_pad_types.h` | none (Np/AppContent), read (pad) |

## Sweeps

Recorded verbatim, so a later pass can tell "not implemented" from "not searched".

### 2026-12-07 (kk) — first full sweep, all 14 checkouts

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `SaveDataDialog` | bbport `src/runtime_services.c`; GPCS4 `Emulator/RegisterModules.cpp`; Kyty `src/Dialog.cpp`; resogun-recomp `tests/test_services.c`; Ryty `core/libs/prx/libSceSaveDataDialog/Export.cpp`; shadPS4 `src/core/libraries/libs.cpp` | fpPS4, obliteration, opengnm, opengnm-stack, peggle2recomp, PopCapFramework, uplift, vulkan-ps4 |
| `scePadOpen` | bbport `src/runtime_pad.c`; GPCS4 `SceModules/ScePad/sce_pad_types.h`; resogun-recomp `src/runtime_pad.c`; Ryty `core/libs/prx/libScePad/Export.cpp`; shadPS4 `src/core/libraries/pad/pad.h` | fpPS4, Kyty, obliteration, opengnm, opengnm-stack, peggle2recomp, PopCapFramework, uplift, vulkan-ps4 |
| `ProcessDeferredMessage` | PopCapFramework `source/SexyAppFramework/SexyAppBase.cpp:4145` | all 13 others |
| `SexyAppBase` | PopCapFramework `source/demos/XMLDemo/XMLDemoApp.h` | all 13 others |
| `MpegAudio\|mp3` | — (see note) | all 14 |
| `NpCheckCallback\|AppContent` | — | all 14 |
| `avcodec\|ATRAC9\|atrac9` | Ryty `core/libs/prx/libSceAudiodec/src/Codecs.cpp`; Kyty `src/Audio.cpp`; shadPS4 `src/core/libraries/ajm/ajm_at9.h`, `ajm_mp3.cpp` | bbport, fpPS4, GPCS4, obliteration, opengnm, opengnm-stack, peggle2recomp, PopCapFramework, resogun-recomp, uplift, vulkan-ps4 |
| `sceGnmSubmitCommandBuffers\|sceGnmDrawIndexAuto\|GnmDriver` | GPCS4 `Emulator/RegisterModules.cpp`; opengnm `tests/test_api.c`; vulkan-ps4 `src/vk_ps4_device.c`; shadPS4 `src/core/libraries/gnmdriver/gnmdriver.cpp`; resogun-recomp `gpu/resogun_gpu.h` | bbport, fpPS4, Kyty, obliteration, opengnm-stack, peggle2recomp, PopCapFramework, Ryty, uplift |

**Note on `mp3`:** the `MpegAudio|mp3` sweep reported no hits anywhere, which was a *pattern* miss, not
a coverage gap: shadPS4's implementation is `ajm_mp3.cpp` and the `avcodec|ATRAC9|atrac9` sweep found
it. This is why the rule above requires a second wording before a gap is recorded.

**What the sweep changed.** B4 now has a concrete implementation reference (Ryty) and a NID-naming
reference (shadPS4), so that blocker is "adapt", not "unknown"; B7 has a real decoder to port
(`ajm_mp3.cpp`) instead of an open question; B3 is now documented as *falsified against the engine*
(the framework's deferred list is a `std::deque<MSG>`, so the parked vector is a different
structure); and B8's Np/AppContent half is confirmed uncovered by every reference.

### 2026-12-07 (kk) — stub index 190–215 resolved by NID against the references

`P2_STUB_DUMP=1` gives the module and NID of every stub; the same NIDs are string-keyed in the
reference trees, so the whole unanswered dialog family on the frame tail is now named:

| Stub | Module | NID | Function | Named by |
| --- | --- | --- | --- | --- |
| 190 | libSceCommonDialog | `uoUpLGNkygk` | `sceCommonDialogInitialize` | Kyty `Libs/LibDialog.cpp` |
| 191 | libSceSystemService | `1n37q1Bvc5Y` | `sceSystemServiceGetDisplaySafeAreaInfo` | Kyty `Libs/LibSystemService.cpp` |
| 193 | libSceSystemService | `rPo6tV8D9bM` | `sceSystemServiceGetStatus` | Kyty `Libs/LibSystemService.cpp` |
| 194 | libSceSystemService | `656LMQSrg6U` | `sceSystemServiceReceiveEvent` | bbport `src/import_names.inc` |
| 195 | libSceUserService | `yH17Q6NWtVg` | `sceUserServiceGetEvent` | Kyty `Libs/LibUserService.cpp` |
| 196 | libSceNpManager | `3Zl8BePTh9Y` | `NpCheckCallback` | Kyty `Libs/LibNet.cpp` |
| 197 / 198 | libSceErrorDialog | `WWiGuh9XfgQ` / `9XAxK2PMwk8` | `sceErrorDialogUpdateStatus` / `...Terminate` | resogun-recomp `src/import_names.inc` |
| 199 / 200 / 201 | libSceMsgDialog | `6fIC3XKt2k0` / `Lr8ovHH9l6A` / `ePw-kqZmelo` | `sceMsgDialogUpdateStatus` / `...GetResult` / `...Terminate` | bbport, resogun-recomp |
| 202 / 203 / 204 | libSceInvitationDialog | `9+g9iOq+7kg` / `8XKR6wa64iQ` / `B6HVJtDYxEE` | `...UpdateStatus` / `...` / `...Terminate` | resogun-recomp, shadPS4 `invitation_dialog.cpp` |
| 205 / 206 / 207 | libSceNpCommerce | `LR5cwFMMCVE` / `r42bWcQbtZY` / `m-I92Ab50W8` | `...UpdateStatus` / `...` / `...Terminate` | bbport, shadPS4 `np_commerce.cpp` |
| 208 / 209 / 210 | libSceNpProfileDialog | `haVZE9FgKqE` / `8rhLl1-0W-o` / `0Sp9vJcB1-w` | `...UpdateStatus` / `...GetResult` / `...Terminate` | bbport `src/import_names.inc` |
| 211 / 212 / 213 | libSceSaveDataDialog | `KK3Bdg1RWK0` / `yEiJ-qqr6Cg` / `YuH2FA7azqQ` | `sceSaveDataDialogUpdateStatus` / `...GetResult` / `...Terminate` | Kyty `Libs/LibDialog.cpp`, resogun-recomp |

This settles what the frame-tail pump `0x4039ec60` is: a **common-dialog result pump** with one arm per
dialog family (bit 0x01 error, 0x10 invitation/Np-commerce, 0x20 Np-profile, 0x40 save-data), each arm
asking that family's `UpdateStatus` for `3` (`FINISHED`) before folding `GetResult` into its callbacks.
The parked title delegate sits in the save-data arm's queue, which is why (kj) measured it as a dead end
for the title path rather than as its start.

### 2026-12-07 (kl) — six more checkouts (20 total)

Added on request and swept immediately: `ChonkyStation4`, `oosdk_libraries`, `EmuFive`, `OrbisGL`, `liborbis`,
`orbital-qemu` (sparse: `hw/ps4` only). Patterns and results:

| Pattern | Hits in the new checkouts | Not covered by |
| --- | --- | --- |
| `scePadOpen` | ChonkyStation4 `OS/Libraries/ScePad/ScePad.cpp:13` (NID `xk0AcarP3V4` → `scePadOpen`); liborbis `liborbisPad/source/orbisPad.c:216` (client call shape) | oosdk_libraries, EmuFive, OrbisGL, orbital-qemu |
| `SaveDataDialog` | ChonkyStation4 `OS/Libraries/SceSaveDataDialog/SceSaveDataDialog.cpp` — complete export set and status model (see B4) | oosdk_libraries, EmuFive, OrbisGL, liborbis, orbital-qemu |
| `sceGnmSubmit` | ChonkyStation4 `OS/Libraries/SceComposite/SceComposite.cpp:104` | oosdk_libraries, EmuFive, OrbisGL, liborbis, orbital-qemu |
| `sceSystemServiceReceiveEvent` | — | all six |

**Coverage that changed a plan.** B4 stops being "unknown behaviour": ChonkyStation4 is small enough to
adapt directly and states the exact transition our frame tail gates on (`UpdateStatus` 2 → 3, `GetResult`
refusing unless 3). B6 gains a real GCN → SPIR-V translator and disassembler in `orbital-qemu`, which is
the missing half of "decode the guest's shaders" — `gpu/` currently walks packets but does not lift them.
`oosdk_libraries` is explicitly **not** HLE: it is the set of user libraries a title links, so it is
reference for Orbis build/link conventions only. `liborbis` and `OrbisGL` are client-side call-shape
references (how a title is *supposed* to call `scePadOpen`, how it drives GNM for 2D), which is what
confirms our import signatures.
### 2026-12-07 (km) — B1 narrowed on the guest side, no reference involved

The sweep for B1 (`scePadOpen`/`Handler`/`ScreenRouter`) found no upstream implementation of the PS4 screen
router in any of the 20 checkouts (`ScreenRouter`: 0 hits), so this pass's evidence is guest binary plus the
new `P2_CODE_COUNT_PEEK_REG` probe. Recorded so a later pass does not re-search it: the missing piece is
guest code that never runs, not an HLE function with a known behaviour to copy.

### 2026-12-07 (ko) — the title gate and the dialog family, swept again

Patterns and their result (`python3 tools/ref_search.py '<pattern>'`):

| Pattern | Hits (path:line) | Misses |
| --- | --- | --- |
| `SaveDataDialog` | ChonkyStation4 `OS/Libraries/SceSaveDataDialog/SceSaveDataDialog.cpp` (whole file); shadPS4 `src/core/libraries/save_data/dialog/savedatadialog.cpp:24-160`, `savedatadialog_ui.h:186`; Ryty `core/libs/prx/libSceSaveDataDialog/Export.cpp`; resogun-recomp `tests/test_services.c:139`, `src/runtime_services.c:267` | EmuFive, OrbisGL, PopCapFramework, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, uplift, vulkan-ps4 |
| `CommonDialog` | resogun-recomp `src/runtime_services.c:267`, `:276`; shadPS4 `CMakeLists.txt:437-438` | same 12 |
| `ProgressBarSetValue` | fpPS4 `tools/ps4libdoc/known_names.txt:35248`; shadPS4 `system/msgdialog.cpp:118-163` (the MsgDialog twin; SaveDataDialog's progress export is not imported by this game) | EmuFive, OrbisGL, PopCapFramework, bbport, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, uplift, vulkan-ps4 |
| `TitleStateController` | none | all 20 checkouts |
| `MultiplayerModeState` | none | all 20 checkouts |
| `ScreenRouter` | none | all 20 checkouts |

The three guest-side names stay **guest-side**: no reference implements Peggle 2's title controller,
its mode model or its screen router, so those blockers cannot be closed by vendoring. The dialog
family is the opposite: two independent implementations (ChonkyStation4, shadPS4) and a
recompilation's runtime (resogun-recomp) agree on the status values and the error set; only
resogun-recomp finishes a normal dialog at Open (shadPS4 leaves it running until its UI closes it),
and the headless port follows resogun-recomp. `resogun-recomp/src/runtime_services.c:471-479` supplied
the parameter offsets (mode +52, type +56, user data +112) that the implementation now reads.
`docs/MODULES.md` records the resulting behaviour per export with its stub index and numeric NID;
the NIDs came from the guest's own stub table via the new `P2_STUB_DUMP` column, not from a
name-to-NID guess.

### 2026-12-07 (kp) — the timed mutex, and the title gate swept again

| Pattern | Hits (path:line) | Misses |
| --- | --- | --- |
| `MutexTimedlock` | ChonkyStation4 `OS/Libraries/Kernel/pthread/mutex.cpp:55` (status model: `ETIMEDOUT` mapped to `SCE_KERNEL_ERROR_ETIMEDOUT`), `OS/Libraries/Kernel/Kernel.cpp:93` (NID `IafI2PxcPnQ`); Ryty `core/libs/prx/libkernel/Pthread/src/Mutex.cpp:175` (relative duration, deadline-bounded try-lock); GPCS4 `SceModules/SceLibkernel/sce_libkernel_export.cpp:130` (NID `21A7C8D8FC5C3E74`); bbport `src/import_names.inc:656` | EmuFive, Kyty, OrbisGL, PopCapFramework, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4 |
| `MultiplayerModeState` | none | all 20 checkouts |
| `TitleStateController` | none | all 20 checkouts |
| `ScreenRouter` | none | all 20 checkouts |

The NID `21A7C8D8FC5C3E74` is what settles the name: GPCS4's export table is the only place in the
checkouts that spells it, and ChonkyStation4/Ryty supply the semantics (relative microseconds, deadline
acquisition, `ETIMEDOUT` on expiry). The three title-gate patterns stay uncovered, so B1 remains guest
code that never runs, not an HLE behaviour to copy — the pass's measurement of *which* guest code is in
`docs/BOOTLOG.md` (kp).

### 2026-12-07 (kq) — the mode controller's start pass, swept

| Pattern | Hits (path:line) | Misses |
| --- | --- | --- |
| `MultiplayerModeStateController` | none | all 20 checkouts |
| `MultiplayerModeStateModel` | none | all 20 checkouts |
| `PLMModeChangeMessage` | none | all 20 checkouts |
| `IMessageListener` | none | all 20 checkouts |

The four names that make up the title gate's delivery path (the controller whose `HandleMessage` is
`0x3353d0`, the model it writes, the mode-change message class whose vtable is `0x40c306f0`, and the
listener interface such a controller would register as) are absent from every reference checkout, so the
named pump in `docs/BOOTLOG.md` (kq) is guest front-end code with no implementation to copy. What the pass
did add is instrumentation, not HLE: the count probe now prints its own hit total at run end, because a
silent probe is indistinguishable from a function that is never reached (the same run reports 0 hits for
`0x351d60` at 14 s and 1 hit at 20 s).

### 2026-12-07 (kr) — MainController and the spatial input adapters, swept

| Pattern | Hits (path:line) | Misses |
| --- | --- | --- |
| `MainController` | none | all 20 checkouts |
| `SpatialHandlerTree` | none | all 20 checkouts |

`Sexy::MainController` and the `Spatial*` input adapters it constructs are the front end's own classes; no
checkout implements them, so the activation step named in `docs/BOOTLOG.md` (kr) has nothing to copy. The
frame-dump fix in that entry is local instrumentation in `src/runtime/modules/libvideoout.c`, not vendored
behaviour.

### (ks) 2026-12-08 — who dispatches a service start, and who writes the scanout surface
Swept `MultiplexMessageHandler` and `IMessageHandler` (the shape the measurement named: a handler list that
starts what it is handed). Both: **NOT COVERED** by all 20 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty,
OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm,
opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4) — with (kr) this makes
four patterns (`MainController`, `SpatialHandlerTree`, `MultiplexMessageHandler`, `IMessageHandler`) that no
reference implements, so B1 stays guest-side and has no reference to vendor.

Disassembly evidence chain, in the order it was measured:
1. `0x2fb020` (vtable `+0x60`, first slot after `Start`): flushes `[rbx+0x20]` via `0x33e890`, calls
   `[IPopNet+0xd8]`, then destroys `[rbx+0xc0]`,`[rbx+0xb8]`,`[rbx+0xb0]`,`[rbx+0xa8]`,`[rbx+0xa0]`… with
   `call [rax+0x40]` + deleter `call [rax+0x8]`, writing NULL. It is `Shutdown`, not activation — (kr)'s
   reading of its 0 hits is retracted.
2. `0x33e930` (the delegate/multiplexer add) starts its argument: the `MainModalDialogController` created at
   `0x2fa9f6` is added there and its `Start` runs. The guest calls it exactly twice, both inside
   `MainController::Start`, both for handlers embedded in it ((kr): `ctl+0x148`, `ctl+0x188`).
3. `0x3345c0` appears in the image only as a vtable slot (idx12 of `0x40c33f80`); it has **no direct caller**,
   so it can only run through an add of `[X+0xb8]`, which never happens.
4. The pump works: `0x3514a0` backtraces `0x3513ae` ← `[X+0x1a8]` ← `[X+0x20]` ← `0x40806ada`, i.e. the
   per-frame pump walks MainController's multiplexer and forwards into the title controller. Delivery is not the
   defect; the missing registration is.
5. Scanout: `xform_scanout_of(ctx[0x318])` matches no registered flip buffer in an 18 s run (no `[target]` line
   printed), so no composition pass targets the presented surface, and the all-mode dump reports 0 non-black
   pixels of 2,073,600 at flip 1 and at flip 600.

### (kt) 2026-12-08 — the screen/mode selector
Swept `ScreenStack`: **NOT COVERED** by all 20 checkouts. With (kr)/(ks) that is five patterns
(`MainController`, `SpatialHandlerTree`, `MultiplexMessageHandler`, `IMessageHandler`, `ScreenStack`) no
reference implements — the front end's screen stack has no upstream to vendor, so this layer is written from
measurement.

Owner disassembly (`0x40806aa0`, per-frame; `[rbx+0x10]` base, `[rbx+0x18]` end, stride `0x90`,
`ecx = [rbx+0x78]` = current index, `call [rax+rcx+0x88]` with `rdi = &slot+0x60`, then
`jmp 0x408072d0`). Runtime at that instruction: stack = `MainController+0x1a8`, `end-begin = 0x480` = 8 slots,
**index 0 in every sample**, slot 0's Service vtable `0x40c194f0`. `0x40806af0` (next function) empties the
table (`[rdi+0x18] = [rdi+0x10]`) and branches on `esi`; it is not a push. Nothing pushes a second screen, so
the mode controller `[X+0xb8]` never reaches the multiplexer and `0x3345c0` never runs.

What would have to be true: a caller appends a 0x90 entry to `[stack+0x10]`/`[stack+0x18]` and sets
`[stack+0x78]` non-zero (or adds `[X+0xb8]` to the multiplexer at `[X+0x20]` directly). No such caller exists in
the reachable code; input is not the gate (`scePadOpen` is unreached while the pump already runs every frame).

### (ku) 2026-12-08 — the pad path and the service-start loop
Swept `scePadOpen`: **partly covered** — ChonkyStation4 `OS/Libraries/ScePad/ScePad.cpp:150`, GPCS4
`SceModules/ScePad/sce_pad.cpp:59`, Ryty `core/libs/prx/libScePad/Export.cpp:133`, bbport
`src/runtime_pad.c:110` (which refuses the call), liborbis `liborbisPad/source/orbisPad.c:216`, plus name-only
hits in fpPS4 and bbport's import table. NOT COVERED by EmuFive, Kyty, OrbisGL, PopCapFramework,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, uplift, vulkan-ps4. None of
these helps here: the guest never calls `scePadOpen`, so the reference implementations have nothing to fix.

Measured chain (see the (ku) BOOTLOG entry for the disassembly):
1. `P2_TRACE_IMPORT=scePad` — exactly one line, `scePadInit(...) -> 0 from guest 0x405f12da`; no `scePadOpen`,
   `scePadReadState` or `scePadGetControllerInformation` in a 20 s run.
2. `0x405f12b0` (pad manager ctor) tests `scePadInit`'s return (`js` error path, not taken with 0) and builds
   four 0x2c8-byte pad objects with `[+0x1e0] = -1` (unopened handle). So the pad subsystem exists and no handle
   is requested.
3. `MainController::Start` `Init`s all nine services including `[X+0xb8]` (`call [vtable+0x30]` at `0x2fa8ab`);
   only `Start` is missing.
4. `0x40337f10` is the sequenced start (`call [rax+0x10]` IsStarted, `call [rax+0x18]` Start on `[rbx+0x80]`,
   then `call 0x815150` and `[r14+0x10]++`): **0 hits** (`P2_CODE_COUNT=337f10`), and no reference at all —
   `find /g 0x40000000..0x41545000` after relocations, plus a scan for `e8` calls, absolute u32 pointers and
   rip-relative disp32 across the whole image, all report none. It is dead code in this build.

### (kv) 2026-12-08 — the table's identity, by write-watch
Hardware watchpoints on `[MainController+0x1a8]`+0x10/+0x18/+0x78 (set after `0x2fa700`) in a 22 s run:
`0x408079e8`/`0x408079e4` set `begin`/`end` to `0x5555558ec060`, `0x408075d7` raises `end` to `0x…c0f0` (one
`push_back` of 0x90), and `+0x78` is **never written**. `0x40807541..0x408075df` is `std::vector::push_back`
(`add QWORD PTR [r14+0x10],0x90`); `0x408079b0..0x408079f0` rebuilds begin/end from `base + n*0x90`. The table
is a `std::vector<Screen>` with one element, so mode selection would be a second push plus a selector write, and
neither happens. (kt)'s per-slot field values are withdrawn — they were read from a stale `$rax` at the pump's
entry.

## Sweep 2026-12-08 (jw) — the guest's RTTI data imports and `__dynamic_cast`

| Pattern | Hits | Misses |
| --- | --- | --- |
| `ReceiveEvent` | GPCS4 `sce_systemservice.cpp:93` (no body), Ryty `Export.cpp:96` (always NO_EVENT), bbport/resogun `runtime_services.c:396` (`system_event`), shadPS4 `systemservice.cpp:2171` (real queue), fpPS4 `known_names.txt` (name only) | NOT COVERED by ChonkyStation4, EmuFive, Kyty, OrbisGL, PopCapFramework, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, uplift, vulkan-ps4 |
| `__dynamic_cast` | none as an implementation: shadPS4/GPCS4/Kyty forward to their own C++ runtime, which is what this port now does | every checkout for a *guest-side* implementation |
| `_ZTVN10__cxxabiv11` (RTTI vtables) | fpPS4 `tools/ps4libdoc/ps4libdoc.pas:40534` region (`__dynamic_cast`), data-import NID table | no checkout serves the objects as exports |
| `_ZTISt9exception`, `_ZTVSt9bad_alloc`, `_ZSt4cout` | fpPS4 `ps4libdoc.pas` (NID -> name only) | none implement them |

Conclusion recorded for the next pass: the libstdc++ singleton imports have no implementation to
vendor — they are single-instance objects whose Itanium layout is frozen, so serving the host's own
object is the faithful answer (and it is what the exception path already assumes). `__dynamic_cast`
likewise forwards to the host CXXABI entry point, which now resolves through those served vtables.

## Sweep 2026-12-08 (jx) — who writes `app+0x6ee`, and the probe that disagrees with itself

| Question | Evidence | Result |
| --- | --- | --- |
| Who writes `app+0x6ee = 1`? | byte-write scan `c6 8x ee 06 00 00` over `out/game_image.bin` | `0x4039f82a`, inside `0x4039f810`; the only other writer is the reset `0x4039c1aa` (=0) |
| How is `0x4039f810` reached? | `lea -0x56(%rip),%rdi # 0x4039f810` at `0x4039f85f`, followed by `jmp 0x404b9a90` | spawned as a thread by `0x4039f840`, not called |
| What is the thread named? | `0x404b9a90` reads the string at `0x409736e0` | `"SexyThread"` (10 bytes) |
| Is `0x4039f840` reachable directly? | `e8/e9 rel32` + `48 8d 05` scan, plus 8-byte absolute pointer scan over the raw image | none — only through a relocation-patched vtable slot, so static reachability cannot settle it |
| Who reads the loading flag `app+0x6ec`? | `cmpb $0,0x6ec(app)` scan | exactly one site: `0x4039d8d0` inside the loader task update `0x4039d8b0` |
| Does the load start? | probe `0x4039c1a3` | **1 hit**; the reset writes `0x6ec=1`, `0x69e=1` and clears `0x6ed/0x6ee/0x6ef` |
| Do the stage-complete handlers run? | probes `0x4039e2df`, `0x4039e5d7`, `0x4039e7a6`, `0x4039ebda` | 0 hits each in 12 s |
| Does the loader update run? | probes `0x4039d8b0`, `0x4039d8b9`, `0x4039d8d0` | 0 hits each in 12 s — **contradicts (el)**, which places `0x39d8b0` on the per-frame path |
| Is the finish-load thread real? | `P2_THREAD_TRACE=1` exit report | `FinishLoadThreadProc ALIVE tid 847058 entry 0x404b9a60 fn 0x40178db0 ctx 0x…`; wrapper return site `0x4b9a6f` 0 hits; no `sceKernelGetProcessTime` call from `0x40178de8` in the import trace |

Conclusion recorded for the next pass: **do not build on the zero counts.** The positive findings are
solid (the `0x6ee` writer is the `SexyThread` body `0x4039f810`, spawned by `0x4039f840`; the load reset
runs once; the loader task update `0x4039d8b0` is the only reader of `0x6ec`), but the code-count probe
answered 1 hit then 0 hits for the same address across runs and 0 for a function that must run per frame,
so it has to be validated against `0x3a1dc0` (present) before any of its zeros is treated as evidence.
References used: fpPS4 `ps4libdoc.pas` for `0xE09DAC5099AE1D94` = `sceKernelGetProcessTime` (the finish
thread's first import), and the port's own `P2_THREAD_TRACE`/`P2_TRACE_IMPORT` output.

**Update, same pass (jy).** The "do not build on the zero counts" caution above is narrowed: the probe
does fire (positive hits `0x4b9a6d` 2, `0x4039c1a3` 1, `0x178db0` 1), but it misses code that ran before it
finished arming, so a zero means "not after arming". The decisive datum from this pass is not a probe at
all: `P2_APP_STATE=1` in two 40 s runs shows `loaded(0x6ee)` 0 -> 1 and `loadedB(0x6ef)` 0 -> 1 with
`b8d` 1 -> 0, so **the load completes and is not the title gate**, and `frames(0x638)` stays **1** in all 31
samples while flips continue. `0x402ece70` is `A && B && ((C|D) & E)` with `D = (app->[0xb8e] == 0) = 0`,
so the live predicate is `B && C && E` — the virtual call `[module->[0x30] -> +8 -> vtable[0x40]]()` and
`0x402ac130(...)`.

## Sweep 2026-12-08 (ka) — is the frame loop stalled, and what does the screen gate read?

| Question | Measurement | Result |
| --- | --- | --- |
| Does `DoUpdateFrames` run? | probes `0x4039ea86`, `0x4039ea8e` (the two `incl 0x638`) | 200 hits each in 12 s; `0x39ea8e` is 0 at 8 s, so the post-load branch starts between 8 and 12 s |
| Is `frames(0x638)` a frame counter? | `P2_CODE_COUNT_PEEK_REG=rdi:638` at `0x39ea8e` | no: consecutive hits return the same pre-increment snapshot (`+0x638=0`, `+0x63c=10`, `+0x640=1.0`, `+0x658` advancing) — the probe re-reports one execution |
| Is the app rebuilt per frame? | probe on the App ctor `0x401761a0` | no: 1 hit in 12 s |
| Does a served export block the main thread? | timeout report, 22 s | main thread last import `sceKernelUsleep(0x3a98)` from guest `0x39e6d3` (the limiter), and `/proc` shows its `utime` advancing 335 -> 460 -> 589 jiffies over 4 s: it is running, not parked |
| What does the screen gate read? | static read of `0x402ece70` + probes | `A = 0x40178c60(0x402df5d0(module->[0x10], 0x40c1f090))`; A passes once in 40 s while the singleton's `+0x6ee` is 1 |
| Is RTTI on that path? | `P2_TRACE_IMPORT=__dynamic_cast`, 15 s | 0 calls |
| Reference coverage for the frame contract | `tools/ref_search.py 'OrbisAppDriver'`, `'AppDriver'` | no checkout models `Sexy::OrbisAppDriver`; read from the image |

Conclusion for the next pass: the loop iterates and the present path is healthy (59.7 flips/s, 0
unresolvable), so nothing in `gpu/` or the flips is the frontier; the gate's service lookup resolves a
byte that is 0 while the singleton's is 1, and that binding is guest data produced by `0x402df5d0`, not a
runtime export.

## Sweep 2026-12-08 (kb) — the screen gate's object, its fields and its pumps

`0x402ece70` (the gate) reads one object, `[switch+0x80]`, where the switch is the object `0x403000a0` runs
on (vtable `0x40c2fd70`, so it is not the App singleton). Exact field set, from the listing:

| field | role | measured |
|---|---|---|
| `+0x10` | service map, key `0x40c1f090` → the App | valid; `0x40178c60(app)` = `app+0x6ee` |
| `+0x3c` | ready byte, set by the type-1 message | 1 after the third pumped message |
| `+0x30` | attached screen, `lookup(map,0x40c19318)->[0xd0]` | set by the same message |
| `+0x28` | second service map, key `0x40c19318` | set = `+0x10` by the same message |
| `+0x38` | int counter, `js` skips the body when negative | 0 → 1 at the type-1 message |

Class vtables `0x40c2ef80` / `0x40c2f000` / `0x40c2f040`; size 0x40, from `mov $0x40,%edi` at `0x402fa71f`;
constructor `0x402ecd60` (sets only the vtables), reset `0x402ecf70`, release `0x402ecf80`/`0x402ecfb0`,
message handler `0x402ecfe0` (`cmpl $1,0x8(%rsi)`), gate `0x402ece70`.

Pump: `0x40806aa0` — `rax=[rbx+0x10]`, skip when `rax==[rbx+0x18]`, index `[rbx+0x78]`, entry stride 0x90,
`rdi = entry+0x60`, `call *0x88(entry)`. Message types seen in `rsi`: `0x23`, `3`, `1`, `9`, `2`.

Guest heap: freed blocks are quarantined with `P2_POISON=0xDD` (`src/runtime/modules/libc.c`), and the
host allocator was recycling that poison into fresh guest allocations. Measured in this object's
`+0x28`/`+0x30`/`+0x3c` before the fix; fixed by zeroing fresh blocks and clearing the poison at
quarantine release.

## Sweep 2026-12-09 (kc) — the app screen switch and the title controller state machine

Patterns and hits: `TitleStateController`, `ScreenDriver`, `IsScreenReady`, `AppStateController` —
**NOT COVERED** by ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4,
liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
resogun-recomp, shadPS4, uplift, vulkan-ps4. The machine is game-specific and is read from the image.

Map, measured (2026-12-09):

| Address | Role |
| --- | --- |
| `0x403000a0` | app screen switch on `[this+0x220]`, table `0x40300220` |
| `0x403000ce` | state 0: `al = 0x402ece70([this+0x80])`; returns state 1 only when `al != 0` |
| `0x403000e6` | state 1: needs `[[this+0x88]+0x1c] == 1` (the TitleStateController phase) |
| `0x402ece70` | gate: `A && B && ((C\|D) & E)`; `C` needs `module+0x30` and `[screen+8]` |
| `0x402ecd60` | screen ctor (0x40 bytes, sets only the three vtables) |
| `0x402ecfe0` | screen type-1 message handler: `+0x3c=1`, `+0x28=+0x10`, `+0x30=[R+0xd0]` |
| `0x402ecf70` / `0x402ecf80` | reset `+0x38/+0x3c` / release `+0x30` (called from `0x4033e6c0` / `0x4033e6f0`) |
| `0x408072d0` | driver: hides the old current screen (`call *0x58(entry)`) when the index changes |
| `0x40806aa0` | pump: `call *0x88(entry)` with `rdi = entry+0x60` |
| `0x40351370` | controller message handler (types 0xe, 0x1f, 0x1c, 0x5) |
| `0x4035165e` | controller update: switch on `[ctl+0x20]`, table `0x4035183c` (states 0..5) |
| `0x40351c00` / `0x40351c80` / `0x40351d60` | state bodies 0 / 1 / 2 |
| `0x403520e0` | title scene builder (called at `0x40351d81`, tail-called at `0x40351c5d`) |
| `0x403630e0` / `0x403630f0` | `mov (%rdi),%al; ret` / `movb $0,(%rdi); ret` on `[ctl+0x38]` |
| `0x40353960` | writes `movl $1,0x1c` (phase); reached only after controller state 3 |

Probe: `src/runtime/modules/libvideoout.c` `gate_report` / `collect_engine_objects` / `gate_lookup`
(`P2_APP_STATE=1`, `P2_APP_STATE_MS=<ms>`). Trap-based measurement was removed because it starved the run.

## Sweep 2026-12-09 (kd) — the completion flag behind the title controller's state 2

| Address | Role | Evidence |
| --- | --- | --- |
| `0x40350cf0` | controller init/reset: clears `+0xa0` and `+0x1c`, allocates the flag, builds `+0x40` | write watch rip |
| `0x40350d10` | `mov [ctl+0x38], rax` — the flag pointer (allocation from `0x40914b30(1)`) | write watch rip |
| `0x403630d0` / `0x403630e0` / `0x403630f0` | flag setter / getter / clear (`movb $1,(%rdi)`, `mov (%rdi),%al`, `movb $0,(%rdi)`) | disassembly |
| `0x40351c16` | `movl $0x2,0x20(ctl)` inside state body `0x40351c00` | write watch rip |
| `0x40351d60` | state 2 body: calls `0x403520e0`, then `0x403630e0([ctl+0x38])`, advances only if nonzero | disassembly |
| `0x402e2b20` | ctor of the 0x130-byte object at `ctl+0x40`/`+0x48` (vtable `0x40c2d850`) | disassembly |
| `0x402e3490` | its start/dispatch: walks listeners at `+0x18..+0x20`, stride 0x30 | disassembly |
| `0x40774ad0` | `push_back` of a `std::function` into that object's vector at `+0x108` | disassembly |

Measured, not inferred: the flag byte receives **no write** in a 40 s watched run, and the 0x130-byte object
shows no field change in any sample of a 45 s run. `P2_WW_CTL=1` arms the object-precise watch
(`p2_watch_write_obj` in `src/boot/boot.c`); the controller build is `src/runtime/modules/libvideoout.c`.

## Sweep 2026-12-09 (ke) — the front-end message router, and the composition window

Patterns: `Message`, `ScreenManager`, `WidgetManager`. Hits are irrelevant to the port: `Message` only matches
vulkan-ps4 `CMakeLists.txt:30` (`message(FATAL_ERROR ...)`), `ScreenManager` only fpPS4
`tools/ps4libdoc/known_names.txt:10019` (a name table), `WidgetManager` only PopCapFramework changelogs
(`Framework 1.21/1.30`). **NOT COVERED** for the port's question by: ChonkyStation4, EmuFive, GPCS4, Kyty,
OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm,
opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4.

Measured object chain (2026-12-09, live vtables):

| field | object | vtable | role |
| --- | --- | --- | --- |
| `ctl+0x40` | task, 0x130 B | `0x40c2d850` | ctor `0x402e2b20`; slot 3 `0x402e3490` walks listeners at `+0x18..0x20` |
| `ctl+0x48` | messenger, 0xf8 B | `0x40c2dad0` | holds the flag callback vector at `+0x108` |
| `ctl+0x50` | handle, 0x20 B | `0x40c2de20` | `+0x18` = task; enabled at init by `0x402e54a0`; handler `0x402e54c0` for message type `0x16` |

Composition path, measured working: `[target]`/`[shade]`/`[pixel]` lines in `libgnmdriver.c` resolve the
registered scanout surface, cover all 2,073,600 pixels and write them; the input holds only clears
(`-> ff000000`, 0 non-zero channels). Paint-window fix: `paint_left > 0 && --paint_left <= 0` (the `-1`
sentinel closed the window on the first present draw, so no content draw ever executed).

## Sweep 2026-12-09 (kf) — message delivery into the front-end controller

Patterns and hits: `EventBus` (fpPS4 `tools/ps4libdoc/known_names.txt:32400`, a name table),
`onMessage` (orbital-qemu `monitor.c:4155`, its QMP parser), `MessageQueue` (uplift
`uplift/src/syscalls.cpp:1167`, a syscall enum). **NOT COVERED** by: ChonkyStation4, EmuFive, GPCS4, Kyty,
OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm,
opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4.

Measured message path (2026-12-09, live run):

| address | role |
| --- | --- |
| `0x40351370` | controller message entry (0 call sites — vtable only); forwards to `+0x70/+0x78/+0x80` if non-null, then messenger `+0x48` and hub `+0x58` |
| `0x402e4770` | messenger slot 5: accepts `msg->[8]==0xe`, forwards to `vtable[7]` |
| `0x402e4960` | messenger slot 7 |
| `0x403634cb`, `0x4036353b` | hub dispatch: `rdi = [elem+0x18]`, `call *0x8(elem)` (delegate invoker) |
| `0x402e54c0` | handle message handler: only `msg->[8]==0x16`, then `vtable[6]` (a `ret`) |
| `0x403000ed` | app case 1: takes over only when `[ctl+0x1c] == 1` |

Measured nulls: controller `+0x28`, `+0x70`, `+0x78`, `+0x80` are all 0; `module+0x30` is 0 while
`[R+0xd0]` is non-null. Callback registration measured correct: `fn=0x403630d0`, `capture == [ctl+0x38]`
(match=1), vector at `task+0x110` with n=2.

## Sweep 2026-12-09 (kg) — type-0x16 message producers and the callback invoker

Sweep re-run for the producer wording (`MessageQueue`, `EventBus`, `onMessage`) was already recorded for `kf`
and returned no implementation in any checkout. New conclusion from this pass: the producers are the app's own
interface methods, not an engine subsystem a reference could supply.

| address | role | evidence |
| --- | --- | --- |
| `0x40301ed0` + 9 siblings | type-0x16 message producers (two float coordinates) | stack-form `movl $0x16,-0x30(%rbp)`, gate `*(u8*)(*(void**)0x40ca8330+0x69e)`, dispatch `[this+0x180]->vtable[5]` |
| `0x40c2fe80`–`0x40c30200` | runtime-filled interface slots holding those ten producers | live vtable-page scan, 10/10 found |
| `0x402e4770` | messenger slot 5: accepts `msg->[8]==0xe`, forwards to slot 7 | static, 2026-12-09 |
| `0x402e4960` | messenger slot 7: gate `0x402e89e0(&messenger[0x30])` → `task->vtable[5]()` + `task->vtable[6]()` | static, 2026-12-09 |
| `0x403630d0` | flag setter stored in `task+0x110` element 0 | measured capture == `[ctl+0x38]`, match=1 |
| `0x402e54c0` | handle handler: `msg->[8]==0x16`, then `vtable[6]` (a `ret`) | static |

**NOT COVERED** by every reference (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty,
bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
resogun-recomp, shadPS4, uplift, vulkan-ps4): a message/event bus with per-type listener containers. It is
guest-side engine code, so it should not need a reference implementation at all — the missing piece is an
invocation, not a binding.

## Sweep 2026-12-09 (kh) — the [ctl+0x68] state struct and the controller's screen build

| address | role | evidence |
| --- | --- | --- |
| `0x403353a0` | gate: `return *(int*)p != 0` | read directly, 3 instructions |
| `0x403353b0` | reset: `[p]=0; [p+0x18]=0; [p+0x10]=0` | read; called from `0x402ff8e8`, `0x402ffa8b`, `0x402ffba6`, `0x40300009` |
| `0x403520e0` | builds the child screen into `ctl+0x70`, calls `0x403630f0(flag)`, sets `[ctl+0x20]=1` | read; only caller `0x40351d81` (state-2 body) |
| `0x4033593a`, `0x40335a26` | setters of state 1 / 2 on the same struct | `movl $1/($2),(base)` scan |
| `0x40336856`, `0x403367ce` | second pair of setters, state 1 / 2 | same scan |

Measured live: `[ctl+0x68]` non-null, `*(int*)[ctl+0x68] == 0` in every sample of every run.

**NOT COVERED** by all references (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty,
bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
resogun-recomp, shadPS4, uplift, vulkan-ps4): no reference carries this engine's front-end screen-request
struct. It is guest-side state, so no binding can supply it.

## Sweep 2026-12-09 (ki) — the front-end queue dispatcher and the 0x1c/0x1f message entry

| address | role | evidence |
| --- | --- | --- |
| `0x40351370` | controller message entry: type switch driving `[ctl+0x68]` | read in full; 0x1c → `0x40336760` (state 1), 0x1f → `0x403367e0` (state 2), both after `lookup(map, 0x40c303a8)` |
| `0x40336760`, `0x403367e0` | state setters on the service object | callers: `0x403513f0`/`0x40351421`, `0x402ff61c`/`0x402ff682`, `0x40337d11`/`0x40337d73`/`0x40337f37`/`0x40337fb4` |
| `0x40337c50` | manager queue dispatcher: `if ([this+0xa8]==0) return;` then per-element calls, decrement | read; **0 direct callers** |
| `0x40337e00`, `0x40337e90` | per-element handlers that set the state via the setters | read from the dispatcher |
| `0x40815070` | container front accessor used by the dispatcher | called at `0x40337c79`, `0x40337c2b` |

`lea` xref census into `0x40c2f000`–`0x40c30400`: **106 sites**. Service key `0x40c303a8` appears at
`0x402fa4a3`, `0x402fa680`, `0x40327299`, `0x4032758a`, `0x40334561`, `0x40337cfe`, `0x40337d60`, `0x40337e73`,
`0x40337ef1`, `0x40337f24`, `0x40337fa1`, `0x40350c0d`, `0x403513dd`, `0x4035140e`, `0x40351870`, `0x403518a0`,
`0x40351cfd`, `0x40352668`.

**NOT COVERED** by all references (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport,
fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
resogun-recomp, shadPS4, uplift, vulkan-ps4): this engine's front-end queue/dispatcher pair. Guest-side code, so
no binding can supply it; the missing piece is still an invocation.

### kj: container-fill candidates, all measured dead

| Candidate container | Fill site | Verdict |
| --- | --- | --- |
| `manager+0xa8` queue counter (`0x40337c50`) | only `movl $0` at `0x403376f4`, `0x40337af6` | never non-zero → dispatcher unreachable, dead by design |
| `driver+0x138` delegate vector (3 entries, `0x40351070` attach among them) | posted by the attach path, drained at `0x4039f0a8` | drain needs `driver+0x1e4` bits 0x20/0x40; image only ever sets 0x2 (`0x4039f5e5`, `0x4039f75e`) and 0x4 (`0x4039dcd4`); measured `0x1e4 = 0x00` → dead by design |
| app per-type dispatcher → switch `0x402ff5f0` (sets controller state 1/2) | live; direct caller `0x402fb3d4` | reachable, so the failure is upstream: the type-0x1c/0x1f **message is never produced** |
| type-0x1f producer `0x40305180` / `0x403051f0`, type-0x1c `0x40304fa0` / `0x40305090` | runtime-vtable interface slots, no image caller | gate is only `[this+0x180]+0x19 == 0`; owner of the interface unresolved |

Drain gate disassembly anchor: `0x4039f0a8` (`mov 0x140(%r12),%rdi`), `0x4039f0b0` (`mov 0x148(%r12),%r14`),
stride `0x30`, dispatch `call *0x28(%rax,%rbx,1)`. PLT thunks used as the source test: `0x40915610`
(GOT `0x40c51ec8`), `0x40915640` (GOT `0x40c51ef0`); both must return 3.

### kk: producer vtable map (live) and the one live call site

| Producer | Live slot | Caller in image |
| --- | --- | --- |
| `0x40304fa0` (hide, 0x1c) | `0x40c2ff90` | none |
| `0x40305180` (show, 0x1f) | `0x40c2ff98` | none |
| `0x40305090` (hide, 0x1c) | `0x40c30300` | none |
| `0x403051f0` (show, 0x1f) | `0x40c30308` | none |
| `0x40338930` / `0x403389b0` (0x1c) | `0x40c34320` / `0x40c343a8` | none |
| `0x40338a30` / `0x40338aa0` (0x1f) | `0x40c34328` / `0x40c343b0` | none |
| `0x406e2990` (0x1f) | not in the scanned page | **`0x406bcc20`** (record reader, requires each `0x406bf540` field read to return 1) |

The vtable region `0x40c2fd70`–`0x40c30400` is zero in `out/game_image.bin` and filled from relative relocations
at load; there is no `lea` and no 8-byte constant anywhere in the image that points into `0x40c2fe00`–`0x40c30400`,
so the tables can only be named from a live dump. `sw_obj+0x180` (the dispatch target every producer dereferences
at `+0x19`) measures `0`.

### kk sweep (2026-12-08)

- `python3 tools/ref_search.py 'OnScreenShow'` — NOT COVERED by all 21 checkouts (ChonkyStation4, EmuFive, GPCS4,
  Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm,
  opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4).
- No reference implements the title-screen show/hide notification path, so nothing was vendored this pass; the
  behaviour is guest-side C++ and was read from the image only.

### kl: measured message flow at the front end (no reference covers it)

| Site | Evidence | Result |
| --- | --- | --- |
| `0x6bcc20` → `0x6e2990` | `[trace] break hit guest 0x6bcc20 ret=0x406bf4c1`, then `0x6e2990` with `ret=0x406bcc25` | the record-reader → producer call executes; its `rcx`/`r8d` skip gates measure non-zero |
| `0x6e2990` | list walk on `this+0x1268`, `$0x1f` stored at `-0x34(%rbp)` | a record updater, **not** a message producer |
| `0x351370` (controller message entry) | `ret=0x40806ada`, `msg.type=0x2` | entered by the engine messenger; type 2 is not a branch the entry handles |
| `0x2ff5f0` (switch handler) | `ret=0x402fb3d9`, `msg.type=0x23` | entered from the app's per-type dispatcher; type 0x23 is not 0x1f/0x1c |
| `[ctl+0x68]` / `[switch+0x68]` | both `0x56021d355130` | one shared service, so the state channel is wired |
| `0x304fa0`, `0x305090`, `0x305180`, `0x3051f0` | zero hits in 30 s | the producers of types 0x1c/0x1f are never called |
| `[this+0x180]` | `0` on both the switch and the controller | the dispatch sink the producers need is on an object never created here |

### kl sweep (2026-12-08)

- `python3 tools/ref_search.py 'msg.type 0x1f'` — NOT COVERED by all 21 checkouts (ChonkyStation4, EmuFive, GPCS4,
  Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm,
  opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4). No reference
  implements the title screen-notification message flow, so it was read from the image and the live trace only.
- No reference was vendored this pass; the change is a harness facility (`P2_BREAK_GUEST`) written here because no
  checkout covers guest-address execution tracing.

### km: setter callers and candidate sinks (live, measured)

| Item | Value |
| --- | --- |
| `0x3367e0` (state 2) callers | `0x402ff61c`, `0x3513f0`, `0x40337d73`, `0x40337fb4` |
| `0x336760` (state 1) callers | `0x402ff682`, `0x351421`, `0x40337d11`, `0x40337f37` |
| `[sw_obj+0x180]` | `0` |
| `[ctl+0x180]` | `0` |
| `[screen1b8+0x180]` | `0x40c2ea60` (static class descriptor, `[0x40c2ea60]=0x40806ef0`, byte `+0x19 = 0x32`) |
| switch handler message | type `0x23`, caller `0x402fb3d9` |
| controller entry message | type `0x2`, caller `0x40806ada` |
| builders `0x304fa0`/`0x305090`/`0x305180`/`0x3051f0` | zero hits |

The `0x40337c50` manager dispatcher is dead by design (`kj`), so the four live call sites above are exhaustive:
without a `0x1c`/`0x1f` message no instruction can set the controller state.

### km sweep (2026-12-08)

- `python3 tools/ref_search.py 'screen notification class'` — NOT COVERED by all 21 checkouts (ChonkyStation4,
  EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries,
  opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4). Nothing was
  vendored this pass; the obstruction is guest-side object construction read from the image and live trace.

### kn: message-type origin, measured

| Element | Address / value |
| --- | --- |
| screen-table dispatcher | `0x40806aa0`; `call *0x88(entry)` at `0x40806ad3`, `rdi = entry+0x60`, index at `[this+0x78]`, stride `0x90`, bounds `[this+0x10]`/`[this+0x18]` |
| its caller | `ret=0x4033e915` inside broadcaster `0x4033e8e0` (listener loop on `[this+0x10]`, count `[this+0x28]`, stops when `msg[0x10] != 0`) |
| broadcaster's only caller | `0x402fe54b` |
| type-choosing instruction | `0x402fe4fe` `movl $0x1a,-0x558(%rbp)`; message vtable `0x40c30e50+0x10` |
| types observed live | `0x23` (switch), `0x2` (controller), `0x1a` (this site), `0x3` (second broadcast) |
| `0x1f`/`0x1c` builders | `0x304fa0`, `0x305090`, `0x305180`, `0x3051f0` — zero hits |
| `[ctl+0x180]` | `0` (measured at the controller entry hit, `rdi180=0x0`) |
### broadcast listener message type
  NOT COVERED by: ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4


### ko: dispatch-target identity (live)

| Hit | `rdi` | vtable | `[rdi+0x180]` | `msg.type` | caller |
| --- | --- | --- | --- | --- | --- |
| controller entry `0x351370` | the probe's `ctl` | `0x40c37300` | `0` | `0x2` | `0x40806ada` |
| switch handler `0x2ff5f0` | the switch | `0x40c2fd70` | `0` | `0x23` | `0x402fb3d9` |
| builders `0x304fa0`, `0x305180` | — | — | — | — | zero hits |

`0x40806aa0` computes `rdi = table + index*0x90 + 0x60` and calls `*(table + index*0x90 + 0x88)`; since that `rdi`
is the controller, the record lives in the table at `ctl-0x60`, not inside the controller, so per-second
ctl-relative samples of that record are not evidence (the record is populated only around the transition).

### ko sweep (2026-12-08)

- `python3 tools/ref_search.py 'notification class constructor'` — NOT COVERED by all 21 checkouts. Nothing
  vendored; the obstruction is guest object construction read from the image and live trace.

### kp: screen-id writer and transition order (live, measured)

| Item | Value |
| --- | --- |
| mode/screen-id writer | guest `0x807325` = `mov %ebx,0x78(%r14)` in `0x408072d0` |
| watched address | `0x561e10824f40` = `router+0x78` = `sw_obj+0x220` |
| transition loop | `0x408072d0`: `next = 0x40806f90(this)`; exit when `next == [this+0x78]`; hide `*0x58(rec+0x30)`; store id; show `*0x28(rec)` |
| chooser | `0x40806f90`: entry table `[this+0x30] + id*0x20`, gates at `+0x8`/`+0x18`, predicate at `+0x28` |
| order observed (60 s) | ctor `0x2faa30` → transition `0x408072d0` → chooser `0x40806f90` → switch handler `0x2ff5f0` (`0x23`) → controller entry `0x351370` (`0x2`) |
| final state | `mode(0x220)=1`, `phase(0x1c)=0`, `inner(0x20)=2`, `[ctl+0x180]=0` |

The transition is reached and the id advances once; the chooser then always answers with the id already current, so
the loop exits and the screen that builds the notification class is never selected.

### kq: front-end next-screen decision (live, measured)

| Item | Value |
| --- | --- |
| candidate vector | `[router+0x30] + current*0x20`, `vector<Entry>` with 0x68-byte entries |
| observed | 40/40 chooser calls `current=0`, `begin=end=cap=0` — list empty |
| table writer | none: write watch on `[router+0x30]` saw **zero** writes in a 40 s run |
| fallback decider | `*0x70(router+0x48)`; `[router+0x50]=0x403000a0`, `[router+0x60]=app object`, `[router+0x70]=0x4080b8a0` |
| policy | `0x403000a0(app)`, jump table `0x40300220` on `[app+0x220]` (modes 0..7) |
| mode-1 gate | `0x403000ed: cmpl $0x1,0x1c(%rdi)`, `rdi=[app+0x88]` (controller) |
| pass result | `0x403000ff: 2*al + 2` from `0x40352660` → screen 2 or 4 |
| phase writer (only one) | `0x40350cfb movq $0x0,0x1c(%r14)` — the controller constructor |
| phase raise (never reached) | `0x40353a18 movl $0x1,0x1c(%rbx)`, `0x40353a65` |
| raise preconditions | `[ctl+0x48]+0x138` byte, `*0x20([ctl+0x330])`, `0x402e5f80(ctl+0x88)`, then `0x40352ae0([ctl+0x48]+0x110)` |

The front end never registers transitions, so the chooser never evaluates a predicate; it asks the GameApp policy,
which stays on the current mode because the controller's phase is 0 and nothing raises it.

### kr: phase raiser and transition table (live, measured)

| Item | Value |
| --- | --- |
| required by policy | `0x403000ed cmpl $0x1,0x1c(%rdi)`, `rdi=[app+0x88]` |
| field | `[ctl+0x1c]` = `0` all run |
| only writer | `0x40350cfb movq $0x0,0x1c(%r14)` — controller ctor |
| raiser | `0x40353960` (`case phase==0 && 0x402d6680([ctl+0x338])==1` → `0x40353a18 movl $0x1,0x1c`) |
| raiser execution | **never**: breakpoints at `0x353960/0x3539a0/0x3539c7/0x3539d5/0x353ae0/0x353a18` all armed, none fired in 35 s |
| raiser references | no `call rel32`, no 8-byte constant, no slot in controller vtable `0x40c37300` (0–95) |
| transition table | `[router+0x30]` receives **zero writes** in the whole run |
| consequence | no guard is ever evaluated; the 0x1f branch needs a runtime-fabricated call or a field write (a poke) |

Sweeps: `ScreenRouter transition table`, `controller phase state machine update` — NOT COVERED by all 21 checkouts.

### ks: NP callback pump and add-on content inventory (2026-12-09)

Two sweeps, run with `python3 tools/ref_search.py`, for the pass that implemented `libSceNpManager` and
`libSceAppContent`:

`'sceNpRegisterStateCallback'`

| Reference | Hit |
| --- | --- |
| shadPS4 | `src/core/libraries/np/np_manager.cpp:981` (register), `:1007` (A variant) |
| Ryty | `core/libs/prx/libSceNpManager/Export.cpp:192`, `:229` |
| bbport | `src/runtime_services.c:429`, `src/import_names.inc:313` |
| fpPS4 | `tools/ps4libdoc/known_names.txt:33729` (names only) |
| resogun-recomp | `tools/ps4_names.txt:1403` (names only) |
| NOT COVERED | EmuFive, Kyty, OrbisGL, PopCapFramework, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, uplift, vulkan-ps4 |

`'GetAddcontInfoList'`

| Reference | Hit |
| --- | --- |
| shadPS4 | `src/core/libraries/app_content/app_content.cpp:285` (implementation), `:685` (IroTag variant) |
| Kyty | `source/emulator/src/Libs/LibAppContent.cpp:55` |
| bbport | `src/import_names.inc:618`, `scripts/prepare.py:225` (name lists) |
| fpPS4 | `tools/ps4libdoc/known_names.txt:28725` (names only) |
| resogun-recomp | `tools/ps4_names.txt:1539` (names only) |
| NOT COVERED | EmuFive, OrbisGL, PopCapFramework, Ryty, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, uplift, vulkan-ps4 |

The behaviour implemented is shadPS4's (`np_manager.cpp` register/duplicate/delivery contract, `app_content.cpp`
list semantics and `OrbisAppContentAddcontInfo` layout, `app_content_error.h`, `np_error.h`), read for behaviour
and reimplemented in this port's C runtime; the content itself is the user's own `Game/DLC/` folder, read at run time.
The title gate is NOT COVERED by any checkout, as recorded above (kq/kr): no reference models PopCap's screen
transition table.

### kt: screen-mode broadcast and the load-completion callback (2026-12-09)

Two sweeps for the pass that traced gate term C to the screen manager's type-1 handler and the front end's
title request to the controller's un-fired completion callback:

`'ModeBroadcast'` — NOT COVERED by all 20 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL,
PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack,
orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4).

`'ScreenTransitionCallback'` — NOT COVERED by the same 20 checkouts.

What this pass needed is PopCap's own framework — the screen manager's `+0x30` visibility slot, its type-1
"show" message, the `0x30`-stride listener broadcast and the controller's completion `std::function` — and it
is written in the guest image, not in any emulator or recompilation reference. The trace is therefore from the
image plus the live run only: `docs/BOOTLOG.md` (kt) records each hop with its breakpoint, `ret` and register.

### ku: the front end's transition object lifecycle (2026-12-09)

`'Transition'` — hits are all unrelated to a UI transition object: ChonkyStation4's Vulkan image-layout
`transition()` (`GCN/Backends/Vulkan/TextureCache.hpp:41`, `RenderTarget.cpp:67`), EmuFive's HTML/CSS
`cover_transition` (`lib/ps5/store.py:45`, `system.py:1814`), GPCS4's register mask
(`Tools/gc_9_2_1_sh_mask.h:1870`). No checkout models a screen transition object.

`'Delegate'` — hits are generic C++/CLI plumbing: ChonkyStation4's bundled CLI11
(`Dependencies/CLI11/CLI11.hpp:8348`, `:9293`), GPCS4's rtaudio (`3rdParty/rtaudio/.../iasiothiscallresolver.cpp:24`,
`:564`), Kyty's zstd header (`source/3rdparty/zstd/lib/zstd.h:372`). No checkout implements a 0x30-byte
listener/delegate list.

The behaviour under investigation — `SetMode` notifying `0x30`-stride lists, `Start`/`Enable` gating a firing
method, and the completion delegate captured on `[ctl+0x38]` — is PopCap's own framework in the guest image. It
is read from the image and the live run only; `docs/BOOTLOG.md` (ku) records each breakpoint with its armed
byte, `ret` and register state.

## 2026-12-08 (kv) sweep — screen router / screen manager message producers

`tools/ref_search.py` over the vendored trees for the two classes involved in the recorded blocker:

- `ScreenRouter` — **NOT COVERED** by all 18 references (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL,
  PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack,
  orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4).
- `ScreenManager` — only hits are `WebCore::FullscreenManager` symbols in fpPS4's
  `tools/ps4libdoc/known_names.txt`, which are library-name data, not an implementation.

So there is nothing to vendor for this step: the router, its mode switch, the controller's message dispatch and
the phase raiser are all game-code (`Sexy`/PopCap framework code compiled into this title), not Orbis HLE
surface. The vendor-where-possible rule does not apply here, and the recorded blocker must be closed by
understanding this title's own dispatch, not by importing another project's implementation.

### Sweep 2026-12-08 (kw) — message producer / notification queue

Blocker: the router never leaves mode 1 because the title-scene builder `0x403520e0`, entered every frame,
returns at `0x403353a0([ctl+0x68])` with `[[ctl+0x68]] = 0` (measured); only `0x40336760`/`0x403367e0` set it,
from the type-`0x1c`/`0x1f` branches whose posters `0x304fa0`/`0x305090` measure zero hits.

| Pattern | Hits | Misses |
| --- | --- | --- |
| `MessageQueue` | Kyty `sdl2/src/video/haiku/SDL_BWin.h:440,441` (SDL/Haiku window queue, unrelated); fpPS4 `tools/ps4libdoc/known_names.txt:1072` and `ps4_names.txt:1602` (name list only, `_Z21clearIpmiMessageQueuei`); uplift `src/syscalls.cpp:1167` (`EmptyMessageQueue = 597`) | ChonkyStation4, EmuFive, GPCS4, OrbisGL, PopCapFramework, Ryty, bbport, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, vulkan-ps4 |
| `NotifyMessage` | fpPS4 `known_names.txt:8395`, `ps4_names.txt:13213` (WebCore name list) | all 18 others |
| `MessageProducer` | none | all 18 |

No reference implements a guest-engine notification queue, so nothing was vendored: the chain
`0x40351d60 → 0x403520e0 → 0x403353a0 → [[ctl+0x68]]` and its two writers are game code, and no import appears
on the posters' path (their only callees are `0x40914b30` operator new and `0x4080b2b0` queue push). The
earlier `ScreenRouter`/`ScreenManager` sweep stands: not covered by any reference.

### Sweep 2026-12-08 (kx) — app state change / system event delivery

Blocker: the type-`0x1c` poster's gate `BYTE [[this+0x180]+0x19]` is never satisfied because `[obj+0x180]` is
written only by the producer's slot `+0x30` (`0x40300e80`), reached only from AppStateChanged `0x4017a180`
(0 hits), gated by `cmp esi,edx` at `0x4039df5b` on `sceSystemServiceGetStatus[+5]` and `[app+0x914]`.

| Pattern | Hits | Misses |
| --- | --- | --- |
| `sceSystemServiceGetStatus` | shadPS4 `src/core/libraries/system/systemservice.cpp` (the export the record layout here was taken from; its event handling is `sceSystemServiceReceiveEvent` with a real queue, not a state-change virtual) | ChonkyStation4, EmuFive, GPCS4, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, uplift, vulkan-ps4 |
| `GetStatus` | shadPS4 (same file) | all others |
| `is_in_background_execution` | shadPS4 record layout comment | all others |

No reference implements the app's `+0x3d8` state-change virtual or its `+0x914` state field: those are game
code, and the only host input is the status byte. Nothing was vendored, because no reference owns this
behaviour and inventing a background state is a fabricated transition rather than an implementation.

Blocker: the reference emulator asserts `VK_ERROR_OUT_OF_DEVICE_MEMORY` before its first frame, because its
buffer arenas are 4 GiB sparse buffers and this host's software Vulkan reports `maxBufferSize = 4095 MiB`.

| Pattern | Hits | Misses |
| --- | --- | --- |
| `ARENA_PAGE\|sparse buffer\|SparseBinding` | resogun-recomp `gpu/shadps4/video_core/buffer_cache/buffer_cache.h:44` (`MAX_ARENA_PAGE_BITS = 32`) and `buffer.cpp:139` (sparse flags); shadPS4 `src/video_core/buffer_cache/buffer.cpp:116`, `buffer_cache.h:51`; bbport `tools/sparse_host_probe.c:101` (`sparseBinding = VK_TRUE` host probe); GPCS4 `Graphics/Violet/VltAdapter.cpp:205`; vulkan-ps4 `src/vk_ps4_instance.c:126` (sparseBinding off); Kyty (SDL2/SDK headers only) | ChonkyStation4, EmuFive, OrbisGL, PopCapFramework, Ryty, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, uplift |
| `maximum buffer size\|maxBufferSize\|arena page` | resogun-recomp `gpu/shadps4/video_core/buffer_cache/buffer_cache.cpp:68` — the clamp this pass copied (`(u64{2} << arena_page_bits) > instance.GetMaxBufferSize()`), and `buffer_cache.h:42` (comment naming AMD's 2 GiB limit as the reason); bbport `gpu/buffers/buffer_cache.cpp:789` (same two-page assertion, no clamp); shadPS4 `buffer_cache.cpp:334` | ChonkyStation4, EmuFive, Kyty, OrbisGL, Ryty, fpPS4, obliteration, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, uplift, vulkan-ps4 |

Adopted: the resogun-recomp clamp, applied to the emulator build as `tools/shadps4-softvk.patch` (not to
`gpu/`, which the port still does not link), with the origin named in the patched comment and in
`docs/TOOLING.md`. Nothing else in this blocker is owned by a reference: the driver limit itself is a host
property, read at runtime.

## Sweep 2026-12-08 (llm) — the two named guards

Worked: `[[poster+0x180]+0x19]` and the four `sem_wait` workers. Both resolved in disassembly and trace; no
reference implements either, and nothing was vendored.

| pattern | hits | NOT COVERED |
| --- | --- | --- |
| `libSceBink` | none | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4 |
| `bink` | peggle2recomp `docs/DEVELOPMENT.md:109` (renderer: only the three Bink movie shaders go through the creation hook; intro/menu draw path) and `:113` (the intro movie plays at a locked 30 fps; the movie-texture retry is the hitch source) | ChonkyStation4, EmuFive, GPCS4, OrbisGL, PopCapFramework, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, resogun-recomp, uplift, vulkan-ps4 |
| `sem_post worker pool` | none | all 21 checkouts |
| `Poster screen manager` | none | all 21 checkouts |

Reading: the only reference that describes this path at all is peggle2recomp, and it describes the *Xbox 360*
build playing a Bink intro through the same RAD worker pattern — it does not contain a poster/screen state
machine to copy. The game carries RAD's decoder in its own image (`BinkAsy1..4` created by guest code), so
there is no libSceBink HLE to implement and no checkout to borrow one from. Recorded as a miss, not a gap to
fill by writing new code.

## Sweep 2026-12-08 (lnm) — draw stream: which reference implements the present/flip entry point

Patterns: `RequestFlipAndSubmitDone`, `SubmitAndFlipCommandBuffers`.

Hits (behaviour read, nothing copied):

- `GPCS4/SceModules/SceGnmDriver/sce_gnm_submit.cpp:16` — `sceGnmSubmitAndFlipCommandBuffers` signature
  (count, dcbs, sizes, ccbs, sizes, port, index, mode, arg): confirms the nine-argument shape this port reads
  from the recorded guest stack words.
- `GPCS4/SceModules/SceGnmDriver/sce_gnmdriver.cpp:235` — `sceGnmRequestFlipAndSubmitDone` exists as its own
  export; Kyty `source/emulator/src/Libs/LibGraphicsDriver.cpp:30` and bbport
  `gpu/platform/gnm/gnm_driver.cpp:695` agree on the four-argument form.
- `shadPS4/src/core/libraries/gnmdriver/gnmdriver.h:144`,
  `opengnm/docs/reference/driver.md:384`, `ChonkyStation4/OS/Libraries/SceGnmDriver/SceGnmDriver.cpp:13` —
  name/NID tables only; no implementation of the flip itself to vendor.
- `fpPS4/tools/ps4libdoc/known_names.txt:30961` — name only.

NOT COVERED: no reference implements the presentation or the render-target write path, so there is nothing to
copy for the draw-stream question this pass. The finding is guest-side (`P2_GPU_SCAN` shows two pixel programs
in 55 s and none of them renders the scene), and the references confirm only the calling conventions, which
this port already matches.

## Sweep 2026-12-08 (lnn) — sign-in event and the file-request path

Patterns: `sceUserServiceGetEvent`, `OrbisUserServiceEvent`.

- `shadPS4/src/core/libraries/system/userservice.h:50-58` — `enum class OrbisUserServiceEventType { Login = 0,
  Logout = 1 }` and `struct OrbisUserServiceEvent { OrbisUserServiceEventType event; OrbisUserServiceUserId
  userId; }`. This is the layout implemented and tested (two s32, 8 bytes).
- `shadPS4/src/core/libraries/system/userservice.cpp:145` — `sceUserServiceGetEvent` pops from a queue and
  returns `ORBIS_USER_SERVICE_ERROR_NO_EVENT` when empty. The port's queue follows that shape with exactly one
  armed event.
- `GPCS4/SceModules/SceUserService/sce_userservice_export.cpp:11`, `ChonkyStation4/OS/Libraries/SceUserService/
  SceUserService.cpp:12`, `Ryty/core/libs/prx/libSceUserService/Export.cpp:59`,
  `bbport/src/runtime_services.c:394` — signatures/NIDs only; no event is ever queued by those references
  either, so nothing more was available to vendor.
- `fpPS4`, `resogun-recomp`, `opengnm` — name tables only.

NOT COVERED: no reference implements a user-service event source or the file-request/resolver path; the
implemented behaviour is the documented API contract (raise one Login on start) plus the guest's observed
polling, which is recorded in `docs/BOOTLOG.md` (lnn).

## Sweep 2026-12-08 (lno) — the import census and the exports it added

Every checkout in `third_party/refs/` was consulted for each new export before it was written.

| Pattern | Hits | Not covered |
| --- | --- | --- |
| `sceAjmBatchErrorDump` | shadPS4 `src/core/libraries/ajm/ajm.cpp:64` (behaviour: buffer/job validation, the four reported fields) | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, uplift, vulkan-ps4 |
| `sceAjmModuleUnregister` | shadPS4 `ajm.cpp:473` (registration only) | EmuFive, Kyty, OrbisGL, PopCapFramework, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, uplift, vulkan-ps4 |
| `sceRtcGetTickResolution` | shadPS4 `src/core/libraries/rtc/rtc.cpp:1206` | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, uplift, vulkan-ps4 |
| `sceRtcGetCurrentTick` | bbport `src/runtime_rtc.c:90`, Ryty `core/libs/prx/libSceRtc/Export.cpp:186`, shadPS4 `rtc.cpp` | EmuFive, Kyty, OrbisGL, PopCapFramework, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, uplift, vulkan-ps4 |
| `qsort` | none implements the export (only shadPS4's vendored mesa uses its own `ImQsort`) | ChonkyStation4, EmuFive, OrbisGL, obliteration, opengnm-stack, peggle2recomp, uplift, vulkan-ps4 |
| `sceKernelVirtualQuery` | shadPS4 `src/core/libraries/kernel/memory.cpp:144`, struct at `memory.h:55` | EmuFive, Kyty, OrbisGL, PopCapFramework, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, uplift, vulkan-ps4 |

Derived from a reference: `sceAjmBatchErrorDump` (shadPS4, behaviour read, own C written),
`sceRtcGetCurrentTick` base (bbport/Ryty/shadPS4 agree on the 0001-01-01 microsecond tick). No code
was copied in this pass, so nothing is added to `gpu/VENDOR.txt`.

### lp: the notifier's class tables read from a live process (corrects (kk))

- `python3 tools/ref_search.py 'Breakpoint'` — only GPCS4 `3rdParty/tinydbr/tinydbr.h`, Kyty's SDL assert macros and
  bbport `src/runtime_rewatch.c` (perf_event based). None implements a guest-address INT3 arm plus a live-vtable
  heap scan, so the harness facilities stay project-local and nothing was vendored.
- `python3 tools/ref_search.py 'Vtable'` — only SDL/DBus plumbing and Ryty's `GuestLocale::FacetVtable`; no
  reference names an Orbis guest class table.
- **Correction to (kk).** Its "no `lea` and no 8-byte constant anywhere in the image points into
  `0x40c2fe00`–`0x40c30400`" is true of the *slots*, not of the table bases: `0x402f9e26` loads `0x40c2fd60` and
  `0x40300504` loads `0x40c2fe20` (each `+0x10` is stored into the object as its vtable), so the bases are
  code-referenced while the slot contents appear only after the guest's own initialisation. A live dump
  (`P2_DUMP_TABLES`) names the slots; a file read cannot. Measured this pass: `0x40c2fd70+0x58 = 0x402fa700`,
  `+0x68 = 0x402fb300`; `0x40c2fe30+0x20 = 0x40300e80` (producer), `+0x160 = 0x40304fa0` (type 0x1c builder).
- No reference vendored in (lp); nothing added to `gpu/VENDOR.txt`.

### lq: RELA addends are guest-relative (corrects (kk) and (lp))

- **Correction.** (kk) and (lp) concluded the vtable page `0x40c2fe00`–`0x40c30400` is not RELA-filled. That scan
  looked for biased addends (`0x402e2f20`); SELF RELA addends are unbiased guest offsets (`0x2e2f20`) and the
  loader adds `P2_GUEST_BIAS`. Re-scanning for the guest-relative form finds the slots directly:
  `0x00c2d878 ← 0x002e2f20` (Start), `0x00c2ff90 ← 0x00304fa0` (builder 0x1c), `0x00c2ff98 ← 0x00305180`
  (builder 0x1f). Use `tools/disasm_range.py` for code and a RELA dump for tables; a live dump is confirmation,
  not the only source.
- `python3 tools/ref_search.py 'Start'`/`'transition'` — no checkout models this engine's task lifecycle; nothing
  vendored in (lq).
- No reference implements the screen-registration lifecycle, so the behaviour stays guest-side C++ read from the
  image and the live trace.

### 2026-12-08 (md) — the sweep is mandatory and self-provisioning; B2 and the DLC path re-swept

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `ScreenRouter\|ScreenManager` | fpPS4 `tools/ps4libdoc/known_names.txt:10019` (WebCore's `FullscreenManager`, unrelated) | the other 19 checkouts |
| `AddcontMount\|addcont` | fpPS4 `tools/ps4libdoc/known_names.txt:28706` (`sceAppContentAddcontDelete`); resogun-recomp `run.py:11`; shadPS4 `src/core/emulator_settings.cpp:214` | EmuFive, OrbisGL, PopCapFramework, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, uplift, vulkan-ps4 |
| `gate\+0x80\|ready-flag` | — | all 20 |

What it says: no checkout ships the PS4 front-end router (PopCapFramework holds the engine's message plumbing,
not the console screen wrapper), and the ready-flag at `+0x88` with its `[gate+0x80]` hold is guest-internal
with no upstream counterpart, so B2 stays guest-side. The add-on mount appears upstream only as an API name
(`sceAppContentAddcontMount` in resogun-recomp's import list and shadPS4's user path), which agrees with this
title never importing it: the inventory is the contract ((mb)), not the mount.

The sweep now provisions itself. `python3 scripts/fetch_refs.py` clones the twenty checkouts shallow when
`third_party/refs/` is empty, never touching one that exists, and `tools/ref_search.py` calls it before it
searches, so a fresh clone cannot report "NOT COVERED" because nothing was cloned. `ctest` case
`pass_commit` fails when a pass has no recorded sweep section here.

### 2026-12-08 (me) — add-on directory layout, after moving the dump to `Game/CUSA00743`

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `addcont\|DLC` | peggle2recomp `tools/ps4_dlc/ps4pfs.py:13` (a PKG tool, not a mount); resogun-recomp `run.py:10` (`--dlc DIR` beside the save); shadPS4 `src/sdl_window.cpp:85` (`SDLCALL`, a substring, unrelated); vulkan-ps4 `tests/test_validation.c:2304` (`dlci`, a substring, unrelated) | EmuFive, OrbisGL, PopCapFramework, obliteration, oosdk_libraries, opengnm, opengnm-stack, uplift |

What it says: no checkout defines the directory layout this port uses; resogun-recomp's `--dlc DIR` is
the closest shape and is the same idea the runtime already implements (add-ons in a folder beside the
save or the game). The two substring hits are noise and are listed so a later sweep does not read them as
coverage. Nothing was vendored this pass.

### 2026-12-08 (mf) — dashboard palette, and the dump folder named by its title id again

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `wordmark\|branding\|logo` | peggle2recomp `NEXT_STEPS.md:114` (window icon made by `tools/make_icon.py`); resogun-recomp `recomplauncher.json:142` (`skip_intro`, an "Intro logos" setting); shadPS4 `README.md:16` (a badge image); orbital-qemu `qdict-test-data.txt:2096` (`bootlogo.h`, unrelated test data) | uplift, vulkan-ps4 |

What it says: no checkout shares palette or branding code, so there is nothing to port or copy. The
closest precedent is that an emulator front end treats the game's intro logos as a setting the user can
skip, which is unrelated to this dashboard. The palette stays this repository's own: it samples the
wordmark image and names the values in `scripts/progress_image.py`. Nothing was vendored.

### 2026-12-08 (mg) — `sceKernelVirtualQuery`, and the screen manager's own fields re-swept

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `VirtualQuery` | shadPS4 `src/core/libraries/kernel/memory.h:55` (`struct OrbisVirtualQueryInfo`), `memory.cpp:144` (the export), `src/core/memory/kernel.cpp:436` (`MemoryManager::VirtualQuery`, the answer rules); ChonkyStation4 `OS/Libraries/Kernel/Kernel.hpp:68,272` (struct and signature only); Ryty `core/libs/SceTypes.hpp:132` (`VirtualQueryInfo`); fpPS4 `tools/ps4libdoc/known_names.txt:32086` (the name) | EmuFive, OrbisGL, liborbis, obliteration, oosdk_libraries, opengnm-stack, orbital-qemu, uplift, vulkan-ps4 |
| `OrbisVirtualQueryInfo` | shadPS4 `src/core/libraries/kernel/memory.h:55` (the 72-byte layout with its `static_assert`), `src/core/libraries/vr_tracker/vr_tracker.cpp:111` (a caller) | every other checkout, including ChonkyStation4 and Ryty, which name the type but not the field offsets |

What it says: the export is covered by shadPS4 as a *complete* implementation, so (mg) implemented it from
that reference rather than inventing a shape — the struct layout, the `is_flexible`/`is_direct`/`is_stack`/
`is_pooled`/`is_committed` bit order and the EACCES answer for an unmapped address all come from
`memory.h:55` and `memory/kernel.cpp:436`. What is this port's own is the region model behind it (direct
pools with the guest's allocation bounds, one committed page for anything else), because this runtime has no
virtual memory map to walk. The guest's own use of the answer was read from the image, not from a
reference: `0x408e5aa1` tests bit 1 of the byte at `+0x20` and `0x408e5aa7` requires type 0 at `+0x1c`.

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `0x402ad300\|screen manager update` | — | all 20 checkouts (the routine is this title's own front end) |
| `is_flexible\|is_committed` | shadPS4 `src/core/memory/kernel.cpp:494-497` | the other 19 |

The second sweep is the one behind this pass's measurement: the screen manager's per-frame update
(`0x402ad300`), the pending-transition rule (`0x402ae7a0` is `return [pending+8] == 5`) and the controller's
tick dispatch are guest-internal front-end code, so no checkout covers them and nothing was copied for them.

### 2026-12-09 (mh) — the front-end router (`switch+0x1a8`) and its 0x20-byte slots

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `ScreenDriver` | shadPS4 `externals/mesa-kosmickrisp/externals/mesa/src/glx/glxclient.h:173` (`glXGetScreenDriver`), `g_glxglvnddispatchindices.h:53` (`DI_GetScreenDriver`) | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, uplift, vulkan-ps4 |
| `screen table` | none | all 21 checkouts |
| `PushScreen` | none | all 21 checkouts |

What it says: no checkout models this title's front-end router. The two shadPS4 hits are the vendored Mesa
GLX dispatch table and have nothing to do with a PS4 screen stack, so nothing was copied; the router is read
from the image (`0x40806af0` builder, `0x40806f90` index read, `0x40806ccc`/`0x40807350` insertion, and the
consumer gate `0x40807308`-`0x40807341`). The measurement itself — 8 empty slots at `router+0x30`, index
`+0x78` 0 -> 1 — is in `docs/BOOTLOG.md` (mh).

### 2026-12-09 (mi) — the front-end screen router's record table and its sync

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `ScreenRouter` | none | all 21 checkouts |
| `ScreenLayer` | fpPS4 `tools/ps4libdoc/known_names.txt:8462` and `ps4_names.txt:13280` (a WebKit `setRootFullScreenLayer`, not a PS4 screen stack) | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4 |
| `deferred screen` | none | all 21 checkouts |

What it says: the router's record table, its per-frame sync and the record show/hide trampolines are this
title's own front-end code, so nothing was copied. The measurement that the records are populated and that
the sync stops before its show call is in `docs/BOOTLOG.md` (mi).

### 2026-12-09 (mj) — the engine's type-0xe message and the controller's completion flag

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `type 0xe` | none | all 21 checkouts |
| `message type 0xe` | none | all 21 checkouts |
| `Mailbox` | shadPS4 `src/core/emulator_settings.h:429` and `src/imgui/big_picture/settings_dialog_imgui.h:116` (a Vulkan present mode), resogun-recomp `gpu/shim/resogun_settings.h:131` and `gpu/shadps4/video_core/amdgpu/pm4_cmds.h:1183` (PM4 present mode) | OrbisGL, PopCapFramework, liborbis, obliteration, oosdk_libraries, opengnm-stack, peggle2recomp, uplift, vulkan-ps4 |

What it says: the engine's message-type numbering is this title's own; no checkout models it, so the
type-0xe producers were read from the image (`0x402e7f47` to `0x4030282a`, listed in `docs/BOOTLOG.md` (mj)).
The `Mailbox` hits are unrelated present-mode enums. Nothing was copied.

### 2026-12-09 (mk) — the loading-state model and its message

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `SetLoadingProgress` | none | all 21 checkouts |
| `loading screen state` | none | all 21 checkouts |

What it says: no checkout models the front end's loading-state object or its message numbering, so the
type-0x17 sender can only be read from this title's image. Nothing was copied.

### 2026-12-09 (ml) — the front-end loading object graph and its message (#2)

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `FrontEnd` | shadPS4 `CMakeLists.txt:1127` -> `src/shader_recompiler/frontend/translate/export.cpp` (shader translation, unrelated) | EmuFive, OrbisGL, PopCapFramework, Ryty, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, peggle2recomp, uplift, vulkan-ps4 |
| `loading progress callback` | none | all 21 checkouts |

What it says: no checkout models the guest's front-end loading object or its message flow. Nothing was copied.

### 2026-12-09 (mm) — descriptor/user-data mapping and loading-subsystem dispatch

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `descriptor set` | shadPS4 `src/video_core/renderer_vulkan/vk_descriptor_set.cpp` and headers (the port already vendors this path) | EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, uplift |
| `user data descriptor` | none | all 21 checkouts |

What it says: the guest engine's loading-subsystem dispatch and its user-data descriptor mapping are this
title's own; nothing was copied.

### 2026-12-09 (mn) — libSceNet, the libScePosix socket calls and the P2P socket type

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `sceNetSocket` | shadPS4 `src/core/libraries/net/net.cpp` (the implementation), `tests/network/test_net_lib.cpp` (its own tests); Ryty `core/libs/prx/libSceNet/Export.cpp` (descriptor table); liborbis `libps4link/source/commands.c` (a caller); bbport `src/runtime_services.c:404` maps every `sceNet*` to `net_unreachable` (nothing to copy) | EmuFive, Kyty, OrbisGL, PopCapFramework, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, uplift, vulkan-ps4 |
| `SO_NBIO` | shadPS4 `net_types.h:95`, `net_log.cpp:413`; Ryty `libSceNet/Export.cpp:62,536`; bbport's vendored shadPS4 copy | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, uplift, vulkan-ps4 |
| `SOCK_DGRAM_P2P` (the virtual port) | shadPS4 `net_translate.cpp` (`ToHostSocketKind`, `ToP2PAddress`) and its P2P transport | all other 20 checkouts: no checkout serves the P2P types without a relay, so the plain-socket rule here is this port's own reading of the API |
| `sceNetResolverStartNtoa` | shadPS4 `net/net_resolver.cpp`; Ryty `libSceNet/Export.cpp` | EmuFive, Kyty, OrbisGL, PopCapFramework, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, uplift, vulkan-ps4 |
| `OrbisNetCtlInfo` / `GetInfo` codes | shadPS4 `network/netctl.h:26-79`, `network/netctl.cpp`, `network/net_ctl_codes.h` | all other 20 checkouts |

What was copied: the sockaddr layouts and the family/type/level/option values, the FreeBSD errno
numbers and the `0x80410100 | errno` net error base from shadPS4's `net/`; the idea of a descriptor
table with a `fail()` that records the errno and answers `-1` from Ryty. The code itself is C, as the
runtime requires, and the two references' behaviour is re-expressed rather than transcribed. What is
this port's own: the shared guest descriptor table between files and sockets, and serving the P2P
types as plain host sockets with the virtual port recorded but unused (no relay exists here).

### 2026-12-09 (mo) — the signed-out error dialog and the libstdc++ `_Stolx` helper

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `sceErrorDialogUpdateStatus` | shadPS4 `src/core/libraries/ime/error_dialog.cpp:189` (the status query) and `:208` (its export table), `system/commondialog.h:14-19` (the status values); resogun-recomp `src/runtime_np.c:214` (the export list) and `:100-146` (the lifecycle, with its "finished at once (offline, no dialog UI)" note), `src/import_names.inc:595` | EmuFive, Kyty, OrbisGL, PopCapFramework, bbport, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, uplift, vulkan-ps4 |
| `SIGNED_OUT dialog` (what the engine does after dismissing it) | none | all 21 checkouts |
| `_Stolx` | none | all 21 checkouts |
| `_ZNSt8ios_baseD2Ev` | none | all 21 checkouts |

What was copied: the status values (NONE 0 / INITIALIZED 1 / FINISHED 3), the error set
(`0x80B80003` not initialized, `0x80B80004` already initialized, `0x80B8000D` null argument) and the
headless "finish at once" lifecycle from shadPS4 and resogun-recomp, and the parameter layout
`{size +0, errorCode +4, userId +8}` from shadPS4 `ime/error_dialog.cpp`. The code is C in
`src/runtime/modules/liberrordialog.c`, re-expressed rather than transcribed. What is this port's
own: answering `sceErrorDialogUpdateStatus` without advancing the state, so a poll loop that reads
before it opens sees NONE, and the once-per-open print of the error code and user that named
`0x80550006` in the run. `_Stolx` is this port's own reading of the libstdc++ internal helper - no
checkout names it, and its errno pointer is written 0 or `ERANGE` for the conditions glibc sets
`errno` for.

### 2026-12-09 (mp) — the viewport registers and the draw chain behind the guest's own frame

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `PA_CL_VPORT` | peggle2recomp `runtime/xenos.h:26` (the register numbers), shadPS4 `src/core/devtools/gcn/gcn_context_regs.cpp:234-235` (their names) | EmuFive, OrbisGL, PopCapFramework, Ryty, liborbis, obliteration, oosdk_libraries, opengnm-stack, resogun-recomp, uplift, vulkan-ps4 |
| `draw_auto` | shadPS4's vendored mesa tree (`externals/mesa-kosmickrisp/.../d3d12_compute_transforms.cpp:189,398`) only | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, uplift, vulkan-ps4 |

What was copied: nothing. The viewport fields this port applies (`PA_CL_VPORT_XSCALE 0x10f`,
`XOFFSET 0x110`, `YSCALE 0x111`, `YOFFSET 0x112`) are the register numbers peggle2recomp names and
shadPS4's GCN context table lists; the transformation itself is the GCN definition
`pixel = ndc * scale + offset`, written in this port's own code. No checkout submits this engine's
draw chain, so the draw execution and the constant-buffer gap are this port's own reading of the
guest's stream.

### 2026-12-09 (mq) — the per-quad textured draw that the frame's UI layers need

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `blit texture rect` | none | all 21 checkouts |
| `IMAGE_SAMPLE` (only the fetch that a textured quad needs) | shadPS4 `src/shader_recompiler/frontend/translate/*` and the vendored mesa tree | the other 20 checkouts carry no shader translation |

What it says: no checkout implements an executed textured quad for this engine's stream - the
sampling blit this port has is its own code in `src/runtime/modules/libgnmdriver.c`. Nothing was
copied for this pass; the measurement that the constants and the transform are already correct is
this port's own reading of the guest's descriptor at `SH 0x50`.

### 2026-12-09 (mr) — the per-quad draw: vertex descriptors and blend control

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `vertex buffer descriptor` | shadPS4 `externals/mesa-kosmickrisp/.../si_state_draw.cpp:2109`; vulkan-ps4 `src/vk_ps4_command.c:1387` | ChonkyStation4, EmuFive, Kyty, OrbisGL, PopCapFramework, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, uplift |
| `CB_BLEND0_CONTROL` | shadPS4 `src/core/devtools/widget/cmd_list.cpp:981`, `devtools/gcn/gcn_context_regs.cpp:200` | EmuFive, OrbisGL, PopCapFramework, Ryty, liborbis, obliteration, oosdk_libraries, opengnm-stack, peggle2recomp, resogun-recomp, uplift, vulkan-ps4 |

What was copied: nothing. The quad stage is this port's own code in
`src/runtime/modules/libgnmdriver.c`; the two references only name the registers whose values the
stage reads from the guest's own stream (`CB_BLEND0_CONTROL` enable bit, vertex descriptor fields).

### 2026-12-09 (ms) — the fill draw and the DCB copy packets

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `IT_COPY_DATA` | shadPS4 `src/core/devtools/gcn/gcn_op_names.cpp:90-91` (the opcode's name only) | ChonkyStation4, EmuFive, OrbisGL, PopCapFramework, Ryty, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, peggle2recomp, uplift, vulkan-ps4 |
| `IT_WRITE_DATA` | shadPS4 `src/core/devtools/gcn/gcn_op_names.cpp:30-31` (name only) | ChonkyStation4, EmuFive, OrbisGL, PopCapFramework, Ryty, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, peggle2recomp, resogun-recomp, uplift, vulkan-ps4 |

What was copied: nothing. The fill executor (`quad_exec` with no texture) and the two dumps
(`P2_GPU_MEMSCAN` now reachable from a plain run, `P2_GPU_MEM_DUMP`) are this port's own code. The
references only name the two packet opcodes that the opcode census already shows this engine never
emits in the sampled window.

### 2026-12-09 (mt) — the viewport register

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `VPORT_XSCALE` | peggle2recomp `runtime/draw.cpp:867`, `runtime/xenos.h:26` (`PA_CL_VPORT_XSCALE = 0x210F`); shadPS4 `src/core/devtools/gcn/gcn_context_regs.cpp:234-235` | EmuFive, OrbisGL, PopCapFramework, Ryty, liborbis, obliteration, oosdk_libraries, opengnm-stack, resogun-recomp, uplift, vulkan-ps4 |

Copied: the register address and its meaning only (peggle2recomp `runtime/xenos.h:26`); the sanity
guard and the fill-target fix are this port's own code. `docs/REFERENCES.md` covers both licences.

### 2026-12-09 (mu) — the colour target register

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `CB_COLOR0_BASE` | orbital-qemu `hw/ps4/liverpool/gca/gfx_7_2_d.h:40` (`mmCB_COLOR0_BASE 0xa318`); shadPS4 `src/core/devtools/gcn/gcn_context_regs.cpp:48-49` | EmuFive, OrbisGL, PopCapFramework, Ryty, liborbis, obliteration, oosdk_libraries, opengnm-stack, peggle2recomp, resogun-recomp, uplift, vulkan-ps4 |

Copied: nothing. Both hits only name the register the port already reads at index `0x318`; the write
registry and the copy test are this port's own code.

### 2026-12-09 (ai) — BC3 atlas decoding

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `DXT5 BC3`, `bc3_decode` | none | all 19 checkouts |
| `BC3` | resogun-recomp `gpu/shadps4/video_core/texture_cache/host_compatibility.cpp:33` (`BC3 = 1 << 13`), `:102`; vulkan-ps4 `src/vk_ps4_command.c:694,707` | EmuFive, OrbisGL, obliteration, opengnm-stack, uplift |

Copied: nothing this pass. The local `resogun-recomp` checkout carries vendored shadPS4 texture-cache
code and is the reference the next pass reads for the 4096-wide BC3 block walk.

### 2026-12-09 (mw) — the 1D-thin tiling mode

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `Thin1DThin` | resogun-recomp `gpu/shadps4/video_core/amdgpu/tiling.h:94` (the enum value), `texture_cache/tile.h` (the macro-tile table) | EmuFive, OrbisGL, PopCapFramework, Ryty, liborbis, obliteration, oosdk_libraries, opengnm-stack, peggle2recomp, uplift, vulkan-ps4 |

Copied: nothing. The checkout names the tiling mode this port's T# decode reports (13); it has no
detile routine to copy, so the walk itself remains this port's own code.

### 2026-12-09 (mx) — compressed tile strides

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `image tile stride` | none | all 19 checkouts |

Copied: nothing. The corrected walk derives from the BC3 layout (one byte per texel, 16 bytes per 4x4
block) and the existing macro-tile geometry, not from a reference implementation.

### 2026-12-09 (my) — address resolution extents

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `resolve extent` | none | all 19 checkouts |

Copied: nothing. The one-extent-per-word resolver is this port's own change, derived from the measured
divergence between two internal resolvers rather than from a reference.

### 2026-12-09 (mz) — empty-atlas detection

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `empty texture retry` | none | all 19 checkouts |

Copied: nothing. The spread probe and its one-second gate are this port's own code, derived from the
measured sparsity of the guest's atlas.

### 2026-12-09 (na) — pixel program multiply operand

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `pixel program multiply operand` | none | all 19 checkouts |

Copied: nothing. The coefficient lookup (`p2_program_tint`) reads the guest's own SMRD scalar loads
through this port's existing `xf_ps_scalars`, so no reference covers it and none is needed.

### 2026-12-09 (nb) — sampled-range byte diff

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `sampled range byte diff` | none | all 19 checkouts |

Copied: nothing. The instrument is the port's own; the bound on the tiling walk follows the resolved
span this port computes, not a reference routine.

### 2026-12-09 (nc) — aperture bit in a 256-byte-unit base

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `aperture bit GPU address` | none | all 19 checkouts |

Copied: nothing. The rule comes from the guest's own words: `0x01e71380 << 8` has bit 32 set and the
masked value names the pool page that holds the atlas.

### 2026-12-09 (nd) — composite layer overwrite

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `layer overwrite composite surface` | none | all 19 checkouts |

Copied: nothing. The layer order is the guest's own draw order, read from its command stream.

### 2026-12-09 (ne) — composite ping-pong order

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `ping-pong composite copy chain` | none | all 19 checkouts |

Copied: nothing. The chain is read from the guest's own draw stream.

### 2026-12-09 (nf) — PS4 block-compressed texture tile order

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `micro tile 4KB block compressed BC3` | none | all 19 checkouts |
| `Thin1DThin\|Display2DThin` | none reported by the tool | all 19 checkouts (the shadPS4 checkout does hold `src/video_core/amdgpu/tiling.h`, which names both modes; the tool's pattern did not reach it) |
| `GetTiledAddress\|ComputeTiledAddress\|tile_manager` | none | all 19 checkouts |

**Found outside `third_party/refs/`:** `peggle2-nx` (ChanseyIsTheBest), `lib/conv/ptx.js` and
`tools/ps4_dlc/ptx.py`. `MORTON = [0, 3, 1, 4, 2, 5]` and `ps4Untile` give the layout: a row-major
grid of 8x8-block tiles (32x32 texels, 1024 bytes), each tile in Morton order with the index bits
x0, y0, x1, y1, x2, y2 from the lowest. The same repository's notes state it plainly: "Textures are
BC3 on both, 720 art on the 360 and 1080 on the PS4 (in 8x8-block Morton tiles)".

Copied: nothing. Both files are GPL-3.0 and this project is GPL-2.0, so the behaviour was read and
reimplemented in `xf_surface_offset_bc()`; the walk was then checked against the guest's own dumped
atlas before it was used (vertical neighbour difference 0.88 against 2.53 and 17.18 for the two
candidate walks this port had).

### 2026-12-09 (ng) — where a sprite's screen rectangle comes from

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `PA_CL_VPORT_XSCALE\|viewport scale offset` | `shadPS4/src/video_core/amdgpu/regs_primitive.h`, `GPCS4/Graphics/Gnm/GnmRenderState.h`, `Kyty/.../HardwareContext.h` | — |
| `SPI_SHADER_USER_DATA_VS\|user_data_vs` | `GPCS4/Graphics/Gnm/GnmConstant.h`, `orbital-qemu/.../gfx_7_2_d.h` | — |
| `sprite rect from draw state` | none | all 19 checkouts |

**What the references do.** Every one of them executes the guest's own vertex program and applies the
viewport registers to its output; none derives a sprite rectangle from the draw state, because none needs
to. `shadPS4` reads the viewport from `PA_CL_VPORT_XSCALE` and its neighbours
(`src/video_core/amdgpu/regs_primitive.h`) and hands it to the shader as a uniform, which is what this
port does.

**What that means for the port.** The port does not execute the vertex program; it approximates it with a
pixel-to-NDC matrix read from the V# at SH `0x54`. The measurement in (ng) shows that approximation is
complete for the draws the guest submits (a full-target quad with unit UVs), so the rectangle the sprite
needs is produced by the vertex program itself, not by any state the port can read beside it. The
references are therefore not a source for this: the answer is in the guest's shader, and the next step is
to disassemble it.

Copied: nothing.

### 2026-12-09 (nh) — the vertex program's constants

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `S_BUFFER_LOAD_DWORDX4\|s_buffer_load` | `shadPS4/src/shader_recompiler/frontend/decode.cpp`, `GPCS4/Graphics/Gcn/GcnCompiler.cpp` | — |
| `SPI_SHADER_USER_DATA_VS_0` | `orbital-qemu/.../gfx_7_2_d.h` (`0x4c`), `GPCS4/Graphics/Gnm/GnmConstant.h` | — |

**What the references say.** `SPI_SHADER_USER_DATA_VS_0` is SH `0x4c`, so user data 8..11 is SH `0x54` —
the descriptor this port already reads. `shadPS4`'s decoder names `S_BUFFER_LOAD_DWORDX4` the same way
`tools/gpu_shader.py` does. Nothing in the references puts a sprite rectangle in the vertex program's
constants, and the measurement in (nh) agrees: the only constant is the projection.

Copied: nothing.

### 2026-12-09 (ni) — a draw's primitive type and its vertex count

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `VGT_PRIMITIVE_TYPE` | `Ryty/core/libs/prx/libSceAgc/Shader/include/ShaderConstants.hpp:19` (`0x242u`), `ChonkyStation4/GCN/RegisterOffsets.hpp:7082`, `bbport/tools/re/pm4_scan_names.py:71`, `Kyty/source/emulator/src/Graphics/Graphics.cpp:1154` | — |
| `quad split from a triangle strip` | none | all 19 checkouts |

**What the references say.** `VGT_PRIMITIVE_TYPE` is the UCONFIG register `0x242`, which is the word this
port reads for the split. No checkout turns a strip's vertex count into quads: shadPS4, GPCS4 and Kyty all
hand the strip to the GPU and let it rasterize, so there is no reference answer for where one quad ends and
the next begins.

**What that means for the port.** The split has to be read from the guest's own vertex order, which is the
next measurement in (ni). Copied: nothing.

### 2026-12-09 (nj) — the scissor rectangle

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `PA_SC_GENERIC_SCISSOR` | `ChonkyStation4/GCN/RegisterOffsets.hpp:5088-5089`, `GPCS4/Tools/gc_9_2_1_sh_mask.h:15891`, `Kyty/source/emulator/src/Graphics/Graphics.cpp:976-977`, `bbport/tools/re/pm4_scan_names.py:23` | — |
| `scissor_rect` | `shadPS4/externals/mesa-kosmickrisp/.../pvr_arch_cmd_buffer.c` only | every other checkout |

**What the references say.** `PA_SC_GENERIC_SCISSOR_TL` is context `0x190` and `BR` is `0x191`, with TL and
BR packing `(y << 16) | x`. Kyty's reset values are `0x80000000` and `0x40004000`, i.e. a 16,384-wide
rectangle that no target can be inside — the "nothing written yet" case the port's guard rejects.

Copied: nothing.
### 2026-12-09 (nk) — the viewport register and the colour-control mode

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `VPORT_XSCALE` | `ChonkyStation4/GCN/RegisterOffsets.hpp:4969`, `GPCS4/Tools/gc_9_2_1_sh_mask.h:16352`, `Kyty/source/emulator/src/Graphics/Graphics.cpp:1043`, `bbport/tools/re/pm4_scan_names.py:26`, `fpPS4/tools/gfx6_chip/si_ci_vi_merged_offset.h:4998`, `opengnm/include/pm4/amdgfxregs.h:4246`, `orbital-qemu/hw/ps4/liverpool/gca/gfx_7_2_d.h:833`, `peggle2recomp/runtime/xenos.h:26`, `shadPS4/src/core/devtools/gcn/gcn_context_regs.cpp:234` | EmuFive, OrbisGL, PopCapFramework, Ryty, liborbis, obliteration, oosdk_libraries, opengnm-stack, resogun-recomp, uplift, vulkan-ps4 |
| `CB_COLOR_CONTROL` | `ChonkyStation4/GCN/RegisterOffsets.hpp:528`, `GPCS4/Tools/gc_9_2_1_sh_mask.h:18031`, `Kyty/source/emulator/src/Graphics/Graphics.cpp:840`, `Ryty/core/libs/prx/libSceAgcDriver/Graphics/src/State.cpp:483`, `bbport/tools/re/pm4_scan_names.py:30`, `fpPS4/tools/gfx6_chip/si_ci_vi_merged_offset.h:557` | EmuFive, OrbisGL, PopCapFramework, liborbis, obliteration, oosdk_libraries, opengnm-stack, resogun-recomp, uplift, vulkan-ps4 |

**What the references say.** `PA_CL_VPORT_XSCALE` is `0xA10F`, i.e. context register `0x10F`, in every checkout
that names it, and bbport prints the stride the guest uses (`0x10f + n * 6`). `peggle2recomp/runtime/xenos.h:26`
is the exception: it names `0x210F`, and the port had copied that address, so it read a window this guest never
writes and fell back to a full-target viewport on every draw. The guest's own census settles it: `0x10F` is
written, `0x210F` is not. `CB_COLOR_CONTROL` is `0xA202`; Ryty (`State.cpp:483`) says mode 0 disables colour
writes, which is the reason the previous pass read it — but this guest never writes the register, so the zero
there is "never written", not "disabled".

Copied: nothing.

### 2026-12-09 (nl) — the primitive-type numbering, and the register that would move a non-indexed vertex

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `TriangleList` | `ChonkyStation4/GCN/Backends/Vulkan/Pipeline.cpp:81`, `bbport/gpu/render/gcn_to_vk.cpp:51`, `shadPS4/src/shader_recompiler/frontend/translate/translate.cpp:316`, `resogun-recomp/tests/test_pipeline_binary_cache.cpp:229`, `peggle2recomp/runtime/draw.cpp:740`, `PopCapFramework/source/SexyAppFramework/D3DInterface.cpp:1590` | EmuFive, GPCS4, OrbisGL, Ryty, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, uplift, vulkan-ps4 |
| `VGT_DMA_BASE` | `ChonkyStation4/GCN/RegisterOffsets.hpp:6981-6982`, `GPCS4/Tools/gc_9_2_1_sh_mask.h:17955`, `bbport/gpu/cp/cp_pm4.h:123-124`, `fpPS4/tools/gfx6_chip/si_ci_vi_merged_pm4defs.h:457`, `opengnm/include/pm4/amdgfxregs.h:4772-4776`, `orbital-qemu/hw/ps4/liverpool/gca/gfx_7_2_d.h:2316-2317`, `shadPS4/src/video_core/amdgpu/pm4_cmds.h:303-305`, `resogun-recomp/gpu/shadps4/video_core/amdgpu/pm4_cmds.h:301` | EmuFive, Kyty, OrbisGL, PopCapFramework, Ryty, liborbis, obliteration, oosdk_libraries, opengnm-stack, peggle2recomp, uplift, vulkan-ps4 |

**What the references say.** `VGT_PRIMITIVE_TYPE` numbers the primitives as 1 point list, 2 line list, 3 line
strip, **4 triangle list**, 5 triangle fan, 6 triangle strip (`shadPS4/src/video_core/amdgpu/regs_vertex.h:11-24`).
The 360 port of the same engine maps the same numbers the same way, and adds 13 = quad list and 8 = rect list
(`peggle2recomp/runtime/draw.cpp:740-748`); the Sexy framework submits its sprite batches as one
`D3DPT_TRIANGLELIST` draw (`PopCapFramework/source/SexyAppFramework/D3DInterface.cpp:1590`). This port had
`4` as a fan and `2` as a triangle list, two values off. Drawing a 6-vertex list as its own triangles was tried
and measured black (see `docs/BOOTLOG.md` (nl)), because the guest's fifth and sixth vertices carry a
`0xff7fffff` pad; the numbering correction is therefore recorded but not landed.

**What that means for the port.** Moving a non-indexed draw's first vertex is the only mechanism that could
give two identical launch states different geometry, and it exists in hardware as `VGT_DMA_BASE`/`_HI`
(context `0x27E8`/`0x27E7`). This guest writes neither: `P2_GPU_CTXREGS=1` lists the 178 context registers it
does write and `0x220..0x25F` (the vertex buffer table) and `0x27E7/0x27E8` are not among them. So the
explanation has to be the vertex data itself, read at the wrong moment — which is the next measurement.

Copied: nothing.

### 2026-12-09 (nn) — the pixel program's own interpolation, as the next link

| Pattern | Hits in the tree | Not searched this pass |
| --- | --- | --- |
| `nterp` (any interpolation reference, `-l`) | `shadPS4/src/shader_recompiler/frontend/translate/vector_interpolation.cpp`, `.../translate/export.cpp`, `.../translate/translate.cpp`, `.../translate/scalar_flow.cpp`, `.../translate/translate.h`, `bbport/gpu/render/raster_bind.cpp` | EmuFive, GPCS4, OrbisGL, Ryty, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, uplift, vulkan-ps4, ChonkyStation4 |
| `V_INTERP_P1_F32` (port side) | `gpu/shader_translator.cpp`, `tools/gpu_shader.py`, `tools/gpu_dump.py` | the same list |

**What the references say.** `shadPS4` decodes `V_INTERP_P1_F32`/`V_INTERP_P2_F32` from the instruction words in
`vector_interpolation.cpp` and reads the exports and parameter offsets in `export.cpp`; neither needs state this
port does not already latch. So the guest's pixel program can be executed by the composition from bytes the port
already reads, and the per-draw atlas-to-screen mapping has a place to come from.

**What that means for the port.** The next measurement owns the question: dump the pixel program and its constant
block for the draw that composes `0x1f88900` and read whether it computes UV from the pixel position and a
per-draw rectangle. If it does, the composition must run that mapping instead of mapping UV `0..1` onto the atlas.

Copied: nothing.

### 2026-12-09 (oo) — the per-draw vertex offset, and where the sprite rectangle is not

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `vertex offset` | `Ryty/core/libs/prx/libSceAgcDriver/Execution/src/Driver/Draw/Draw.cpp:188` (`parameters.firstVertex`), `Ryty/.../Driver/Draw/IndirectDraw.cpp:30`, `shadPS4/src/shader_recompiler/frontend/fetch_shader.cpp:80` ("V0 is always the vertex offset"), `shadPS4/src/shader_recompiler/frontend/fetch_shader.h:53`, `resogun-recomp/gpu/shadps4/shader_recompiler/frontend/fetch_shader.cpp:147`, `resogun-recomp/.../fetch_shader.h:51`, `bbport/gpu/shader/frontend/translate/translate.cpp:336`, `GPCS4/Misc/PsslBcTest.cpp:751-753` | ChonkyStation4, EmuFive, Kyty, OrbisGL, PopCapFramework, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, uplift, vulkan-ps4 |
| `VGT_DMA_BASE` | `shadPS4/src/video_core/amdgpu/pm4_cmds.h:303-305`, `resogun-recomp/gpu/shadps4/video_core/amdgpu/pm4_cmds.h:301-303` | EmuFive, Kyty, OrbisGL, PopCapFramework, Ryty, liborbis, obliteration, oosdk_libraries, opengnm-stack, peggle2recomp, uplift, vulkan-ps4 |

**What the references say.** The hardware adds a **per-draw vertex offset** to the index a vertex shader fetches
with, and `shadPS4` states it plainly: the first VGPR is always that offset. `Ryty`'s AGC driver keeps it as
`parameters.firstVertex` per draw. This guest's per-draw register `0x102` steps by the draw's own vertex count
(measured from the raw stream, `docs/BOOTLOG.md` (oo)), so it is that offset; `VGT_DMA_BASE` is the indexed-draw
form, and this guest sends `IT_DRAW_INDEX_AUTO` only, so it never writes it.

**What that means for the port.** The offset is real and it is now known; reading it is not the fix by itself,
because the 700 records it selects hold full-target quads and zero-width ones. The sprite rectangle has to come
from the shader, and the next measurement is the pixel program's own `S_LOAD_DWORDX4` sources.

Copied: nothing.

### 2026-12-09 (pp) — the draw packet, and the register no reference names

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `DrawIndexAuto` | `shadPS4/src/core/libraries/gnmdriver/gnmdriver.cpp:484` (`sceGnmDrawIndexAuto` writes `index_count, 2` plus `WriteNop<3>`), `shadPS4/src/core/libraries/gnmdriver/gnmdriver.h:46`, `shadPS4/src/video_core/amdgpu/pm4_cmds.h:320` (`PM4CmdDrawIndexAuto`), `vulkan-ps4/src/vk_ps4_command.c:407`, `opengnm/tests/test_api.c:35`, `opengnm-stack/docs/getting-started.md:110`, `resogun-recomp/src/import_names.inc:712` | EmuFive, OrbisGL, PopCapFramework, liborbis, obliteration, oosdk_libraries, orbital-qemu, peggle2recomp, uplift |
| `0x102` as a context-register index | **none** — no checkout names it; `grep` over `shadPS4/src/core/libraries/gnmdriver/gnmdriver.cpp` and `src/video_core/amdgpu/*.h` returns nothing, and `gfx_7_2_d.h` has no register at that offset | every checkout |

**What the references say.** The draw packet this guest sends is `sceGnmDrawIndexAuto`'s: two payload words, the
vertex count and the initiator `2`, followed by a three-word `NOP`. There is no index-buffer address and no
instance count in it, so the per-sprite data cannot be hiding in a third word - which is what rules out the
"indexed or instanced path" explanation for this stream. Context register `0x102` is named by no reference; its
meaning here is measured from the guest's own stream (it steps by the previous draw's vertex count).

**What that means for the port.** The stream is fully accounted for: draw packets of known shape, one launch state
per submission, and one register that moves. The missing UI draws are absent from the stream, not lost in decode.

Copied: nothing.

### 2026-12-09 (qq) - the update gate, and the screen no reference implements

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `DoUpdateFrames` | `third_party/refs/PopCapFramework/source/SexyAppFramework/SexyAppBase.cpp:2221` (`bool SexyAppBase::DoUpdateFrames()`), `:2215` (`DoUpdateFramesF`), `:2201` (`UpdateFrames`) | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, peggle2recomp, uplift, vulkan-ps4 |
| `ScreenManager` | **none** - only unrelated WebCore names in `fpPS4: tools/ps4libdoc/known_names.txt:10019-10020` | every checkout |

**What the reference says.** In the vendored framework, `DoUpdateFrames()` calls `UpdateFrames()` unconditionally on
the non-demo path, and `UpdateFrames()` does `mUpdateCount++`, `mWidgetManager->UpdateFrame()`,
`mMusicInterface->Update()`, `CleanSharedImages()`. The per-frame work is not conditional in the reference, so the
guest's extra gate (`0x402ece70`) is a layer this title adds. No checkout implements the screen manager that gate
reads, so the install path has to be read from this guest's own bytes.

**What that means for the port.** The loop and the update both run; the gate is closed on its screen input, and the
field that would hold the screen is never written. Nothing in the references can be vendored for that path.

Copied: nothing.

### 2026-12-09 (rr) - the intro video, and the screen change no reference implements

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `Bink` | none that implement it: only unrelated substrings in `Kyty: source/3rdparty/rijndael/source/rijndael-test-fst.c:418`, `Ryty: core/shader/recompiler/SpirvBackend/src/SpirvBdaRead.cpp:161`, `shadPS4: externals/imgui/docs/CHANGELOG.txt:5609` | ChonkyStation4, EmuFive, GPCS4, OrbisGL, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, uplift, vulkan-ps4 |
| `SwitchScreen` | `PopCapFramework: source/demos/Demo5/GameApp.cpp:397` (`SwitchScreenMode`, a display-mode call) | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, peggle2recomp, uplift, vulkan-ps4 |

**What the references say.** No checkout implements Bink playback or a screen change for this title. The one
reference that covers this game's own boot flow is `peggle2recomp/docs/DEVELOPMENT.md:355`: it records that the game
opens `d:\main.rsb`, polls controllers, looks for `subtitles\wordmark_bjorn_sound.json`, starts Bink threads for the
intro movie, and then reaches the title screen. So the advance path is the guest's own code, and the port has to
follow it rather than vendor it.

**What that means for the port.** The movie plays and ends inside the guest; what is missing is the guest's own
selection of the next screen (`app+0xd0` has no writer in 20 s). Nothing in the references can be vendored for that.

Copied: nothing.

### 2026-12-09 (ss) - the video screen's slots and the service locator

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `service locator` | none that implement it: only unrelated comments in `shadPS4: externals/imgui/docs/CHANGELOG.txt` | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, peggle2recomp, uplift, vulkan-ps4 |
| `red-black` | none that implement it | every checkout |

**What the references say.** Nothing in the tree implements the registry the install function reads, and nothing
implements the video screen's class. `peggle2recomp/docs/DEVELOPMENT.md:355` remains the only record of this title's
own flow.

**What that means for the port.** The advance path is guest code; the port has to follow it. The probe now reads the
tree but does not yet reproduce the guest's lookup, which is recorded as an open item.

Copied: nothing.

### 2026-12-09 (tt) - the lookup's return value

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `service locator` | none that implement it | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, peggle2recomp, uplift, vulkan-ps4 |

**What the references say.** Nothing implements the registry. `peggle2recomp/docs/DEVELOPMENT.md:355` remains the
only record of this title's own flow.

**What that means for the port.** The registry is guest code; the probe now matches the lookup's return convention
but does not yet find the entry, which is recorded as an open item.

Copied: nothing.

### 2026-12-09 (uu) - the Bink movie path

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `bink` | none that decode a Bink frame or run a video screen | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, peggle2recomp, uplift, vulkan-ps4 |
| `video` | none that implement this title's video screen | same 16 checkouts |

**What the references say.** No checkout implements a Bink decode or this title's video screen;
`peggle2recomp/docs/DEVELOPMENT.md:355` records the flow (opens `main.rsb`, starts Bink threads, reaches
the title screen) but not the player class.

**What that means for the port.** The decode is the guest's own code and it runs here; the zero texture
is a port-side question (where `BinkCopyToBuffer` writes against the texture the draw samples), not a
reference question.

Copied: nothing.

### 2026-12-09 (vv) - the app screen state machine

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `state machine` | none that implement this title's screen flow | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, peggle2recomp, uplift, vulkan-ps4 |
| `flow` | none that implement it | same 16 checkouts |

**What the references say.** Nothing implements the screen-flow controller; it is title code.

**What that means for the port.** The wait in state 1 depends on work started at `0x40350ceb`, so the
question is which port-side service that work waits on, not a reference behaviour.

Copied: nothing.

### 2026-12-09 (ww) - the state-1 wait

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `screen flow` | none | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, peggle2recomp, uplift, vulkan-ps4 |
| `state 1` | none | same 16 checkouts |

**What the references say.** Nothing implements this title's screen flow controller.

**What that means for the port.** The unfound writer of `+0x1c` is title code, so the next step is
guest-byte reading of the object's second vtable, not a reference behaviour.

Copied: nothing.

### 2026-12-09 (xx) - the async job flow

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `retry` | none for this flow | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, peggle2recomp, uplift, vulkan-ps4 |
| `job queue` | none | same 16 checkouts |

**What the references say.** Nothing implements this title's job flow or its service call.

**What that means for the port.** The request is guest code; the question is which port-side service it
calls and whether the port answers it.

Copied: nothing.

### 2026-12-09 (yy) - the Np title id and the login event type

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `SetNpTitleId` | Kyty `Network.cpp:1510` (`const NpTitleId*, const NpTitleSecret*`), Ryty `Export.cpp:204` (same), GPCS4 `sce_npmanager.h:80` (`int sceNpSetNpTitleId(void)`) | ChonkyStation4, EmuFive, OrbisGL, PopCapFramework, obliteration, oosdk_libraries, opengnm, opengnm-stack, peggle2recomp, shadPS4, uplift, vulkan-ps4 |
| `EVENT_TYPE_LOGIN` | GPCS4 `SceUserService/sce_userservice_types.h:11` (`LOGIN = 0`) | the other 16 checkouts |

**What the references say.** Two pointers, 16 and 128 bytes, and login is event type 0. The port now
matches both; the login value already did.

**What that means for the port.** The title-id refusal was a real defect and is fixed. The state-1 wait
is not caused by it.

Copied: nothing (behaviour only).

### 2026-12-09 (zz) - login event type and the sign-in notice

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `UserServiceEventType` | shadPS4 `system/userservice.h:50` (`Login = 0`), GPCS4 `sce_userservice_types.h:11` (`LOGIN = 0`), Kyty `LibUserService.cpp:26`, ChonkyStation4, resogun-recomp | EmuFive, OrbisGL, PopCapFramework, Ryty, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, uplift, vulkan-ps4 |
| `SetNpTitleId` | Kyty `Network.cpp:1510`, Ryty `Export.cpp:204` | see (yy) |

**What the references say.** Login is event type 0 and shadPS4 reports SignedIn only under a real
shadNet sign-in (`np_manager.cpp:651`). The port matches both, so neither was the wall.

**What that means for the port.** The state-1 wait was an input wait on the in-engine sign-in notice,
not an HLE value.

Copied: nothing.

### 2026-12-09 (ab) - the front-end message bus

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `message bus` | none that match this title's flow | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, peggle2recomp, shadPS4, uplift, vulkan-ps4 |
| `Store_Timeout` | none | same 16 checkouts |

**What the references say.** Nothing implements this title's front-end message dispatch.

**What that means for the port.** The type-5 message is guest-to-guest traffic, so the next step is the
dispatcher's own code, not a reference behaviour.

Copied: nothing.

### 2026-12-09 (ac) - component activation

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `component activate` | none that model this engine's `+0x18` active byte | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, peggle2recomp, shadPS4, uplift, vulkan-ps4 |
| `0x68 message handler` | none | same 16 checkouts |

**What the references say.** No reference implements the engine's own component activation; it is guest
code in this title.

**What that means for the port.** The next step is a guest-code trace of the activation cascade, not a
reference behaviour.

Copied: nothing.

### 2026-12-09 (ad) - engine component activation

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `activate_component` | none | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, peggle2recomp, shadPS4, uplift, vulkan-ps4 |
| `onActivate` | none that match this engine's `+0x18` byte | same 16 checkouts |

**What the references say.** The activation model is guest code in this title; no reference implements it.

**What that means for the port.** The next step is a guest-code trace from `0x402fa767`, not a reference
behaviour.

Copied: nothing.

### 2026-12-09 (ae) - engine component registry

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `component registry` | none | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, peggle2recomp, shadPS4, uplift, vulkan-ps4 |
| `activation cascade` | none that match this engine's `+0x18` byte | same 16 checkouts |

**What the references say.** The component lifecycle is guest code in this title.

**What that means for the port.** The next step is a guest-code trace of the parent instance, not a
reference behaviour.

Copied: nothing.

### 2026-12-09 (af) - component member init

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `member init call` | none | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, peggle2recomp, shadPS4, uplift, vulkan-ps4 |
| `slot 0x30 init` | none that model this engine's `+0x18` byte | same 16 checkouts |

**What the references say.** The component init/activate split is guest code in this title.

**What that means for the port.** The next step is a guest-code comparison of two owner classes, not a
reference behaviour.

Copied: nothing.

### 2026-12-09 (ag) - virtual attach hook

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `attach hook` | none | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, peggle2recomp, shadPS4, uplift, vulkan-ps4 |
| `virtual no-op` | none that model this engine's `+0x48` slot | same 16 checkouts |

**What the references say.** The attach/activate split is guest code in this title.

**What that means for the port.** The next step is a guest-code trace of the parent's `+0x28` member.

Copied: nothing.

### 2026-12-09 (ah) - screen install and the SpatialExitMessage route

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `screen install activate` | none | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4 |
| `SpatialExitMessage` | none | same 19 checkouts |

**What the references say.** No reference implements this title's screen manager (the `+0x30`
current screen, the type-1 install message, the `vt[0x30]` component activate) or the
`SpatialExitMessage` service. `PopCapFramework` was searched and holds no `ScreenManager` or
`WidgetManager`; fpPS4's only `ScreenManager` hit is WebCore's `FullscreenManager` in
`tools/ps4libdoc/known_names.txt` and is unrelated. The (ah) sweeps confirm the earlier verdict.

**What that means for the port.** The route question is answered by the guest's own code and data
(`0x403000e6` returns `2 + 2*([model] != 0)`, and that record reads 0), not by a reference
behaviour. Nothing was copied.

Copied: nothing.

### 2026-12-09 (au) - profile activation gate

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `OrbisProfileData` | none | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4 |
| `SetActive profile user` | none | same 19 checkouts |
| `active profile index` | none | same 19 checkouts |

**What the references say.** No reference implements a per-user profile apply function (`0x403aef20`),
the `OrbisProfileData` active flag (`+0xbc`) or the listener fan-out (`0x4039de50`) that calls it. The
gate that keeps the front-end screen from being created is guest logic, and the registers the guest
passes (mode 1) are guest data.

**What that means for the port.** The next step is a guest-code trace of the fan-out's inputs, not a
reference behaviour. Nothing was copied.

Copied: nothing.

### 2026-12-09 (av) - the NP state that gates the front-end screen

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `sceNpRegisterStateCallback` | shadPS4 `src/core/libraries/np/np_manager.cpp:981`; ChonkyStation4 `OS/Libraries/SceNpManager/SceNpManager.cpp:19`; GPCS4 `SceModules/SceNpManager/sce_npmanager_export.cpp:26`; Ryty `core/libs/prx/libSceNpManager/Export.cpp:192`; bbport `src/runtime_services.c:429`; fpPS4 `tools/ps4libdoc/known_names.txt:33729`; resogun-recomp `tools/ps4_names.txt:1403` | EmuFive, Kyty, OrbisGL, PopCapFramework, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, uplift, vulkan-ps4 |
| `NpState SignedIn` | none | all 19 checkouts |
| `OrbisNpState` | fpPS4 `tools/ps4libdoc/known_names.txt` (name only) | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, uplift, vulkan-ps4 |

**What the references say.** shadPS4 stores one state callback and delivers a state through its
check-callback pump, which is the model `src/runtime/modules/libnpmanager.c` already follows. No
reference records what this title does with the state value, and none has a SignedIn fixture: the
mapping "state 2 opens the front end" is this title's own code (`0x403aef20`) and was measured here,
not copied.

**What that means for the port.** The delivered state is the deciding input and the port can set it
honestly (`P2_NP_STATE`); the reference behaviour does not settle which value this title needs. No
reference file was changed or vendored.

Copied: nothing.

### 2026-12-09 (do) - the profile request flag

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `OrbisProfileData flags` | none | all 19 checkouts |
| `profile request pending` | none | all 19 checkouts |

**What the references say.** No reference carries this title's profile-data flag byte (`+0xb0`) or the
per-user wait bit that the parent's screen branch tests. The two predicates are this title's own code
(`0x40849c40`, `0x40849c80`) and were read from the live vtable here.

**What that means for the port.** The next step is a guest-code read of `0x403b14be`..`0x403b1560`, not
a reference behaviour. Nothing was copied.

Copied: nothing.

### 2026-12-09 (ax) - the sign-in model and the request API

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `sceNpCheckNpAvailability` | shadPS4 `src/core/libraries/np/np_manager.cpp:200` | the other 19 checkouts, including peggle2recomp |
| `sceNpCreateRequest` | shadPS4 `np_manager.cpp:1226` (NID `GpLQDNKICac`) | the other 19 checkouts |
| `sceNpGetOnlineId` | shadPS4 `np_manager.cpp:618` | the other 19 checkouts |
| `OrbisNpOnlineId` | shadPS4 `src/core/libraries/np/np_types2.h:465` | the other 19 checkouts |

**What the references say.** shadPS4 keeps a request table and answers an availability check by
comparing the online id against the signed-in user, returning `SIGNED_OUT` when there is no session
and `USER_NOT_FOUND` when the id is another user's. Its `OrbisNpOnlineId` is 16 bytes plus a `-1`
terminator. No reference has a signed-in fixture, so the *value* this title needs (state 2) stays this
title's own fact, measured at `0x403aef20`.

**What that means for the port.** `src/runtime/modules/libnpmanager.c` follows that model and derives
the identity from the host account, so `sceNpGetOnlineId` and `sceNpCheckNpAvailability` agree with
each other and with `sceUserServiceGetUserName`. Copied: nothing (layout and error codes only).

Copied: nothing.

### 2026-12-09 (ay) - the front-end state machine and the screen push

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `MainMenuStateController` | none | all 20 checkouts, including peggle2recomp and shadPS4 |
| `Store_Timeout` | none | all 20 checkouts |
| `screen push by name` | none | all 20 checkouts |

**What the references say.** Nothing: the pattern is this title's own front-end code. The dispatch
model was compared against the title's own queue instead (`0x40806aa0` / `0x40806af0`, callback at
`entry+0x88`, payload at `entry+0x60`).

**What that means for the port.** The remaining work is guest-code analysis of the controller's
internal state, not a reference behaviour. Copied: nothing.

### 2026-12-09 (az) - the message-driven front-end state machine

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `message pump` | none for this title's queue | all 20 checkouts |
| `controller sub-state` | none | all 20 checkouts |

**What the references say.** Nothing: the sub-state machine inside the message handler is this
title's own code. The enqueue/dispatch pair (`0x40806af0`, `0x40806aa0` -> `0x408072d0`) was read
from the title itself.

**What that means for the port.** The next step is naming the UI message producers inside the guest,
not a reference behaviour. Copied: nothing.

### 2026-12-09 (ba) - the one-shot app task latch

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `one-shot task latch` | none | all 20 checkouts |
| `Job::start` | none for this title's flow system | all 20 checkouts |
| `app task` | none | all 20 checkouts |

**What the references say.** Nothing: the flow/latch system (`0x40806af0`, `0x408072d0`,
`0x4033e6c0`) is the title's own. **What that means for the port.** The next step is the vtable slot
that dispatches `0x4033e6c0`, not a reference behaviour. Copied: nothing.

### 2026-12-09 (bb) - the MainController update dispatch

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `MainController` | none | all 20 checkouts |
| `per-frame update slot` | none | all 20 checkouts |
| `controller registry` | none | all 20 checkouts |

**What the references say.** Nothing: the controller list and its dispatch are this title's own code.
**What that means for the port.** The next step is the engine's update list, not a reference behaviour.
Copied: nothing.

### 2026-12-09 (bc) - the app's listener loop and the screen request

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `additional per-frame message` | none | all 20 checkouts |
| `controller listener list` | none | all 20 checkouts |
| `screen transition request` | none | all 20 checkouts |

**What the references say.** Nothing for the framework itself. One reference does settle an open
question: `ChonkyStation4/.../SceUserService/SceUserService.cpp:97` delivers one `Login` event and then
`SCE_USER_SERVICE_ERROR_NO_EVENT`, exactly as `src/runtime/modules/libuserservice.c` does. The
one-event queue is therefore not a port defect, and re-arming it would be a behaviour change no
reference supports.
**What that means for the port.** The remaining gap is the writer of the screen request on the front-end
controller, not a reference behaviour. Copied: nothing.

### 2026-12-09 (bd) - the per-frame dispatch of MainController slot 0x60

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `OrbisGraphicsDriver` | none (dump strings only) | all 20 checkouts |
| `SexyAppBase UpdateFrames` | none | all 20 checkouts |
| `MainController update slot` | none | all 20 checkouts |

**What the references say.** Nothing: the engine is PopCap's `Sexy` framework with a title-specific
Orbis graphics driver, and no checkout vendors it. The one usable fact this pass is the class name
`N4Sexy19OrbisGraphicsDriverE` read live from `0x40c3a9d0`, which is a measurement, not a reference.
**What that means for the port.** The missing dispatch is inside the title's own low-loaded module, so
the next step is disassembling that module rather than consulting a reference. Copied: nothing.

### 2026-12-09 (be) - the per-frame widget-update message

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `UpdateFrame widget message` | `PopCapFramework/.../SexyAppBase.cpp:2201`, `WidgetManager.cpp:474` | the other 19 checkouts |
| `MainController update slot` | none | all 20 checkouts |

**What the references say.** PopCap's `Sexy` framework is vendored, and it defines the update chain:
`SexyAppBase::UpdateFrames()` calls `mWidgetManager->UpdateFrame()`, and `WidgetManager::UpdateFrame()`
calls `UpdateAll()`, which sends the framework's update message to every widget. That fixes the meaning
of the guest's message type `1` (handler `0x402ff380`) without guessing.
**What that means for the port.** The missing piece is the guest's `UpdateAll` walk, which is this
title's own code and is not in any checkout. Copied: nothing.

### 2026-12-09 (bf) - the widget update walk

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `UpdateFrame widget message` | `PopCapFramework/.../SexyAppBase.cpp:2201`, `WidgetManager.cpp:474` | the other 19 checkouts |
| `WidgetManager UpdateAll widget list` | `PopCapFramework/.../WidgetManager.cpp` (walk + per-widget `Update`) | the other 19 checkouts |

**What the references say.** The vendored `WidgetManager::UpdateFrame`/`UpdateAll` matches the guest's
`0x405d78c0`/`0x405d5e00` instruction for instruction: modal flags, `mUpdateCnt`, then a per-widget
virtual update. That is the authority for reading slot `0xc0` as the widget update rather than as a
message send.
**What that means for the port.** The missing piece is which widget is absent from `[wm+0x10]` and who
should add it; both are this title's own code. Copied: nothing.

### 2026-12-09 (bg) - the widget container walk

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `widget UpdateFrame UpdateAll container` | `PopCapFramework/.../WidgetManager.cpp`, `WidgetContainer.cpp` | the other 19 checkouts |
| `Widget AddWidget child list` | `PopCapFramework/.../Widget.cpp`, `WidgetContainer.cpp` | the other 19 checkouts |

**What the references say.** `WidgetContainer::UpdateAll` walks a child list and calls each child's
`Update`, and `AddWidget` appends to that list; this matches the guest's `0x405d5e00` and `0x405d4f00`
instruction for instruction, and confirms that the guest's one `AddWidget` call puts `MainWidget` in the
walk.
**What that means for the port.** The walk is correct and populated. The stall is `[app+0x6ee]`, the app's
loading-complete byte, whose only writer sits in a loading step that nothing calls; that step is this
title's own code and has no reference. Copied: nothing.

### 2026-12-09 (bh) - the screen router and the loading bootstrap

| Pattern | Hits in the tree | NOT COVERED |
| --- | --- | --- |
| `state machine router run loop` | none | all twenty checkouts |
| `LoadingThreadCompleted mLoaded` | none | all twenty checkouts |
| `ScreenManager push screen` | none | all twenty checkouts |

**What the references say.** Two wordings plus a third after the first miss: every checkout reports
`NOT COVERED` for the router loop, for the Sexy-app loading latch pair, and for a screen manager push.
**What that means for the port.** The `0x40300220` jump table, the screen base class `0x40c2f460` and the
`+0x98` subsystem router are this title's own code; there is nothing to copy. Copied: nothing.

## Sweep 2026-12-09 (bi) — the `+0x98` subsystem's start

Patterns: `python3 tools/ref_search.py 'subsystem start virtual slot'`, then
`'service manager start all subsystems'`. Both report **NOT COVERED** by all twenty checkouts
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4). Nothing upstream starts a per-title service subsystem, so the loader
below is this game's own code.

Finding recorded with the repaired fetch counter (armed, summary printed, 14 s, exit 0): `0x403467e0`
(the `+0x98` router registration) has exactly one caller, `0x40346550`, which is vtable `0x40c36800`
slot `0x58`; the `+0x98` class overrides slot `0x58` with `0x40349150`. **Both measure 0 hits**, and
`P2_SCAN_FN=403467e0` finds no live pointer to it in the image, so the path is only reachable through
slot `0x58` — and nothing invokes that slot on this object. Counts on the rest of the chain:
`0x403470cd` 0, `0x40347640` 0, `0x40178c30` 0. Counter calibrated in the same session at `0x405d5e00`
(1 hit, `ret=0x405d793e`), so a zero here is a measured zero and not an instrument failure.

## Sweep 2026-12-09 (bj) — the BC3 atlas decode on the presenting frame

| Pattern | Hits (path:line) | Misses |
| --- | --- | --- |
| `DXT5` | ChonkyStation4 `GCN/Detiler/bcdec.h:13` (a vendored **bcdec**, "BC3 (also known as DXT5)"); opengnm `src/deps/bcdec.h:13` (the same header); PopCapFramework `source/SexyAppFramework/D3D8Helper.cpp:61` (`D3DFMT_DXT5`); fpPS4 `tools/ps4libdoc/list_from_sdk.txt:12335`, `:14296` (`sce::TextureTool::CompressDxt5`/`DecompressDxt5`); opengnm `docs/guides/textures-and-formats.md:46`; vulkan-ps4 `src/mesa_stubs.c:154-155` | NOT COVERED by EmuFive, GPCS4, OrbisGL, Ryty, bbport, liborbis, obliteration, oosdk_libraries, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, uplift |
| `BC3` | ChonkyStation4 `GCN/DataFormats.hpp:35` (`FormatBc3 = 37`); fpPS4 `tools/gfx6_chip/si_ci_vi_merged_enum.h:2185` (`IMG_DATA_FORMAT_BC3 = 0x25`), `:4951` (`FMT_BC3 = 0x33`); orbital-qemu `hw/ps4/liverpool/dce/dce_8_0_enum.h:863`; opengnm `docs/guides/textures-and-formats.md:224`; peggle2recomp `runtime/draw.cpp:319` (this title's formats to `DXGI_FORMAT_BC3_UNORM`); resogun-recomp `gpu/shadps4/video_core/texture_cache/host_compatibility.cpp:33`; vulkan-ps4 `src/vk_ps4_command.c:694` | NOT COVERED by EmuFive, GPCS4, OrbisGL, Kyty, liborbis, obliteration, oosdk_libraries, uplift |

**What the sweep changed.** The format number this port already uses (`37`) is confirmed by two
independent references, and the D3D name the engine's own assets carry (`DXT5`) by a third. Two
checkouts vendor **bcdec**, which is the candidate to replace the local block decoder if it is ever
rewritten; it decodes the same block format, so the test a replacement must pass is the one this pass
recorded: the FNV-1a checksum of the decoded surface (`P2_GPU_ATLAS_SUM=1`), `0x7cfe5bb0296a0d79` for
the 4096x4096 atlas. Nothing was copied this pass: the change is a local optimisation of the port's own
decoder, measured byte-identical to the path it replaced.

## Sweep 2026-12-09 (bk) — the texture decode off the presenting thread

| Pattern | Hits (path:line) | Misses |
| --- | --- | --- |
| `async texture decode thread` | none | all twenty checkouts |
| `decode_on_demand` | none | all twenty checkouts |
| `texture cache` | bbport `gpu/textures/image_spares.h:1-14` (spare images created and bound **on a thread of their own**: `vkBindImageMemory` costs 1-2 ms per texture and ~130 ms for a 480x272 depth image on WDDM/GTX 1050); bbport `tests/test_image_spares.cpp:3`; bbport `README.md:402` (`BB_GC_BUDGET_MB`); resogun-recomp `gpu/shadps4/video_core/texture_cache/texture_cache.cpp:1710` (videomemory budget under pressure); resogun-recomp `src/runtime_memory.c:550`; ChonkyStation4 `GCN/Backends/Vulkan/RenderTarget.cpp:21,30`; Ryty `core/libs/prx/libSceAgcDriver/Execution/src/VulkanDevice.cpp:2402`, `Graphics/src/ShaderResources.cpp:1927`; shadPS4 `externals/CMakeLists.txt:202` (texture cache exceptions); opengnm `docs/reference/driver.md:1693` (TCA unit count) | NOT COVERED by EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm-stack, orbital-qemu, peggle2recomp, uplift, vulkan-ps4 |
| `bc3_decode` (re-run to confirm the decoder itself is unchanged) | none | all twenty checkouts — the two `bcdec.h` copies from (bj) are found by `DXT5`/`BC3`, not by this name |

**What the sweep changed.** The idea of preparing a texture away from the thread that draws is bbport's:
`gpu/textures/image_spares.h` keeps images created and bound by a spare thread and hands them over,
because binding a new image blocks the draw thread. This port has no image objects to spare and decodes
into a plain RGBA array in the runtime, so nothing was copied; the reference is cited as the behaviour a
Vulkan-side upload will need. No checkout decodes a block-compressed texture on a worker thread or splits
a decode across frames (`async texture decode thread` and `decode_on_demand` are covered by none of the
twenty), so the scheduling rule is this port's own and is pinned by `tests/test_compose_slice.c`.

**The blocker's other half, recorded as a miss.** `texture cache` also misses in
peggle2recomp — the reference that maps this title's formats — so there is no per-title hint about when
the game uploads an atlas: the port still infers it from the texture memory holding bytes.

## Sweep 2026-12-10 (bl) — the frame path's repeat full-target copy

| Pattern | Hits (path:line) | Misses |
| --- | --- | --- |
| `full target copy` | none | all twenty checkouts |
| `redundant draw skip` | none | all twenty checkouts |
| `render pass merge` | none | all twenty checkouts |

**What the sweep changed.** The composition this pass measured is the guest submitting the same
full-target copy dozens of times in a row (`P2_GPU_DRAW_CENSUS=16000`: draws #16027..#16069 all read
`cb 0x01f88900 <- T# 0x01f9bf80`, 1920x1080, UV 0..1). No reference checkout merges, dedupes or skips a
repeated draw: every one of the twenty decodes or executes what the guest submits, in order, which is the
correct behaviour for a GPU and the behaviour this port keeps for every draw that is not an exact repeat
of the one before it. Nothing was copied; the rule is local, gated by `P2_GPU_COPY_DEDUPE` (default on)
and recorded in `docs/BOOTLOG.md` (bl).

## Sweep 2026-12-10 (bm) — a draw that samples a texture whose decode is still running

| Pattern | Hits (path:line) | Misses |
| --- | --- | --- |
| `texture decode wait` | none | all twenty checkouts |
| `draw waits for texture` | none | all twenty checkouts |

**What the sweep changed.** No reference checkout makes a draw wait for a texture decode: the emulators
either decode on demand on the calling thread or bind a finished image, and none of the twenty has a rule
for a draw that arrives while a background decode is in flight. The rule this pass adds is local: the draw
waits on the decode's condition variable and then samples the whole surface, which is the pixels the guest
asked for; the alternative (refuse the draw) was the cause of both the non-determinism and the black frame
recorded in `docs/BOOTLOG.md` (bm). Nothing was copied.

## Sweep 2026-12-10 (bn) — a present draw that must not be refused

| Pattern | Hits (path:line) | Misses |
| --- | --- | --- |
| `present draw always executes` | none | all twenty checkouts |
| `flip buffer clear` | none | all twenty checkouts |

**What the sweep changed.** No reference checkout refuses or decides the guest's own present draw: they
submit the guest's command buffer to the GPU, where a draw is always executed. This port had one gate that
could refuse it (the empty-source probe in the identity-copy path), and (bn) removed the refusal for draws
whose target is a registered flip buffer. Nothing was copied.

## Sweep 2026-12-10 (bo) — how a port paces offscreen work against the frame

| Pattern | Hits (path:line) | Misses |
| --- | --- | --- |
| `composition frame budget` | none | all twenty checkouts |
| `full render target copy` | none | all twenty checkouts |

**What the sweep changed.** None of the twenty paces CPU-side composition against the frame; they hand the
guest's command buffer to the GPU, where a copy costs a command and not a memcpy on the submitting thread.
This port must pace its own CPU composition, and (bo) made the pacing a function of the guest's own stream
(bytes per presented flip) rather than of wall-clock time. Nothing was copied.

## Sweep 2026-12-10 (bp) — copying a render target on the CPU

| Pattern | Hits (path:line) | Misses |
| --- | --- | --- |
| `render target resolve blit` | none | all twenty checkouts |
| `full render target copy` | none | all twenty checkouts (also run in (bo)) |

**What the sweep changed.** No reference copies a render target on the CPU: a copy is a command
(`vkCmdBlitImage` or a draw) in every one of them, so none has a full-target copy to skip. This port must do
the copy itself until `gpu/` carries it, which is why the trace's 2 x 8100 KB per flip is a cost here and not
upstream. Nothing was copied.

## Sweep 2026-12-10 (bq) — eliding a copy that only reproduces its source

| Pattern | Hits (path:line) | Misses |
| --- | --- | --- |
| `present copy elision` | none | all twenty checkouts |

**What the sweep changed.** No reference elides a present copy, because none performs it: the guest's copy
is a GPU command in all twenty, and a command that copies A to B costs a command, not 8.1 MB of memcpy.
This port performs it on the CPU, so it can redirect the reader to the source instead. Nothing was copied.

## Sweep 2026-12-10 (br) — a rasteriser's per-row span, and a scaled sample's map

| Pattern | Hits (path:line) | Misses |
| --- | --- | --- |
| `per-row scanline span` | none | all twenty checkouts |

**What the sweep changed.** None of the twenty carries a CPU rasteriser: their spans are computed by the GPU
driver, and their scaled copies are `vkCmdBlitImage`. This port rasterises in C on the submitting thread, so
the span and the sample map are its own to compute once instead of per pixel. Nothing was copied.

## Sweep 2026-12-10 (bs) — a sampling table keyed on a draw's geometry

| Pattern | Hits (path:line) | Misses |
| --- | --- | --- |
| `geometry keyed sampling table` | none | all twenty checkouts |

**What the sweep changed.** None of the twenty has a CPU sampler, so none has a sampling geometry to record:
they sample on the GPU every frame. This port samples in C on the submitting thread, which is why recording the
index and the interpolated tint once per geometry is its own to do. Nothing was copied.

## Sweep 2026-12-10 (bu) — a table that replaces a per-pixel tint multiply

| Pattern | Hits (path:line) | Misses |
| --- | --- | --- |
| `per-pixel texel index table` | none | all twenty checkouts |

**What the sweep changed.** No checkout samples a texture on the CPU, so none has a per-pixel replay whose
multiply could become a byte table: their sampling is one GPU instruction per fragment. This port replays a
recorded geometry on the submitting thread, which is why the table is its own to build. Nothing was copied.

## Sweep 2026-12-10 (bv) — the counting probe, and the app tick

`python3 tools/ref_search.py 'single step instruction counter'` and `'frame tick counter'`: **NOT COVERED** — no
checkout in `third_party/refs/` (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport,
fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
resogun-recomp, shadPS4, uplift, vulkan-ps4) counts guest instruction executions for measurement. The probe is
harness code for this port, so nothing was vendored.

| Blocker | Root cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Cadence of any guest function is unmeasurable | `P2_CODE_COUNT` never re-protects the page after the first fault, so it counts one hit per armed page | none | implemented (cap opt-in, detail suppressed), not fixed | `P2_CODE_COUNT=39e6d3` → 1 hit at 56.2 flips/s (docs/BOOTLOG.md (bv)) |
| Teardown SIGSEGV inside `p2_import_call` (`rsp 0x207eed60`) | not a tree defect: the faulting run used a binary that still contained the reverted present-path `p2_hle_call_guest` experiment, and every dump carried `rax 0x40c2f000` | none | **closed (dt)**, plus a permanent guard | 14 runs of the current tree, 12-30 s, exit 0, no fault line; 30 s run 59.1 flips/s, capture run exit 0 at 40.0 flips/s (docs/BOOTLOG.md (dt)) |
| A guest function called from inside a GNM submission crashes the port | it runs without the guest thread's own stack and FS base | none | fixed: `p2_guest_call_lock()` refuses the call and logs one line | `src/boot/boot.c:1074`, set around `gnm_retire()` at `src/runtime/modules/libgnmdriver.c:12336`/`:12358` |
| App state stays 2 | `A+0x48` stays 0; the `0x4033e6c0` start latch never runs with `rdi = 0x40c2f8f0` | unknown until the counter can measure the gate cadence | open | start latch 1 hit per run, no `40c2f8f0` peek |

## Sweep 2026-12-10 (bw) — the counting probe repaired

`python3 tools/ref_search.py 'code coverage counter'`, `'breakpoint instruction count'`: **NOT COVERED** by every
checkout (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4,
uplift, vulkan-ps4). Harness code for this port; nothing vendored.

| Blocker | Root cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Guest cadence unmeasurable | the disarm test treated an uncapped probe as capped (`0 >= 0`) and stopped after one hit | none | implemented + unit-tested (`tests/test_scan.c` wording) | `P2_CODE_COUNT=39e6d3`: 387 hits vs 396 flips, 55.8 flips/s (docs/BOOTLOG.md (bw)) |
| App state stays 2 | `[switch+0x90]+0x48` is never written: `0x4033e6c0` never runs with `rdi = 0x40c2f8f0`, and `0x402fb300` is never called | `UpdateAll`/widget-walk container | open, cadence now measured | state machine 1,936 hits, `0x402fb300` 0 hits, latch 5 hits (docs/BOOTLOG.md (bw)) |

## Sweep 2026-12-10 (bx) — the per-frame message chain

`python3 tools/ref_search.py 'widget listener registration'`, `'update listener list'`: **NOT COVERED** by every
checkout. The listener container is the engine's own guest C++, so no reference supplies it.

| Blocker | Root cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| App state stays 2 | the controller is not among the listeners its own router broadcasts to, so `0x402fb300` and `0x402fb020` never run and `[switch+0x90]+0x48` is never written | who registers on `[controller+0x180]` | open, chain measured | 486 / 1,936 / 1,636 / 8,260 hits upstream, 0 at `0x402fb300` and `0x402fb020` (docs/BOOTLOG.md (bx)) |
| Guest cadence unmeasurable | fixed in (bw): uncapped probe disarmed on `0 >= 0` | none | implemented + guest-verified | `0x39e6d3` 387 hits vs 396 flips, 55.8 flips/s |

## Sweep 2026-12-10 (by) — the counter's zero, and the controller's message entry

`python3 tools/ref_search.py 'mprotect PROT_NONE fetch breakpoint'`, `'instruction fetch trap single step'`:
**NOT COVERED** by every checkout (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty,
bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
resogun-recomp, shadPS4, uplift, vulkan-ps4). The probe is this port's harness, so nothing was vendored.

| Blocker | Root cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| A zero hit count was read as "never runs" | `P2_CODE_COUNT` reported only hits; a page that was executable again (something restores `PROT_EXEC`) cannot fault, so the zero carried no information | none | implemented + unit-tested + guest-verified: the page's own fault count is printed beside every zero | `40300f50` 2 hits with `605 fault(s) elsewhere` (trap in force); `402fb3ce` 0 hits with `0 fault(s) elsewhere` (not in force), docs/BOOTLOG.md (by) |
| App state stays 2 | not the message entry, as (bx) claimed: `0x402fb300` runs on the controller with a type-5 message; `[switch+0x90]+0x48` is still unwritten | which handler the type-5 dispatch reaches | open, next pass follows the message | `P2_BREAK_GUEST=402fb300` hit, rdi.vt `0x40c2fd70`, msg type 5, ret `0x40303c79`, docs/BOOTLOG.md (by) |

## Sweep 2026-12-10 (bz) — the widget draw pass and its null gate

`python3 tools/ref_search.py 'WidgetManager::DrawScreen'`, `'widget visible DrawAll'`: `PopCapFramework`
source/SexyAppFramework/WidgetManager.cpp:372-408 (`DrawWidgetsTo` walks `mWidgets`, tests `aWidget->mVisible`,
calls `DrawAll`, and `WidgetContainer::DrawAll` at WidgetContainer.cpp:555 calls `Draw` then recurses into the
children) and WidgetContainer.cpp:479-507 (`UpdateAll`, which calls `Update` and walks the same list with no
visibility test). **NOT COVERED** by ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, Ryty, bbport, fpPS4,
liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4. The reference gives the walk order and the visibility rule; this build's extra
`Widget+0x18` null gate in `DrawAll` is measured in the binary, not copied from a reference.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Front end never draws its own screen | `WidgetContainer::DrawAll` (`0x405d60b0`) skips the widget's `Draw` (`+0xd8`) when `Widget+0x18` is null (`test %rax,%rax; je 0x405d6225` at `0x405d615a`), and the live `MainWidget` reads 0 there | what sets `Widget+0x18`; the widget constructor that built this object (`0x40870533` never runs) | open, gate measured | `P2_BREAK_GUEST=405d60b0` hits with `rdi.vt 0x40c2ffb8` and caller `0x405d77f9`; `0x403015b0` 0 hits; `rdi20=0` (docs/BOOTLOG.md (bz)) |
| "Draw family never runs" (previous pass) | withdrawn: `0x40302510`/`0x40302650`/`0x40302770` are primary slots `0x78`/`0x80`/`0x88`, not the widget draw entries; `Draw` is `+0xd8 = 0x403015b0` | none | corrected | `P2_PEEK=0x40c2fe30:24` and `0x40c2ffb8:32` vtable dumps (docs/BOOTLOG.md (bz)) |
| App state stays 2 | `[switch+0x90]+0x48` never observed non-zero by state 2: the guest writes 5/4/1 from boot-time profile threads (`0x402f7bd0`, `0x402f75b3`, `0x402f7672`, all with `r13 = switch+0x90`), long before the app reaches state 2 | the front-end screen must load and draw first | open | `sw90_48=0` in every `[gate]` sample of a 36 s run; writers hit with `r13vt 0x40c2f8f0` |

## Sweep 2026-12-10 (ca) — the draw cadence

`python3 tools/ref_search.py 'WidgetManager::DrawScreen'` was run again for this pass with the same result:
PopCapFramework `WidgetManager.cpp:398-430` (`DrawWidgetsTo` walks `mWidgets`, tests `aWidget->mVisible`, calls
`DrawAll`) and `WidgetContainer.cpp:555` (`DrawAll` calls `Draw` then recurses), **NOT COVERED** by the other
nineteen checkouts. No new pattern was needed; the (bz) sweep stands (`WidgetManager::DrawScreen`,
`WidgetContainer::DrawAll`, PopCapFramework `WidgetManager.cpp:398-430` / `WidgetContainer.cpp:555`, and
**NOT COVERED** by the other nineteen checkouts). The correction below comes from `P2_CODE_COUNT`, which is
this port's harness, so nothing was vendored.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| "DrawAll skips Draw when `Widget+0x18` is null" (bz) | withdrawn: the null branch `0x405d6225` **still** calls `Draw` (`+0xd8`) at `0x405d623f`; the field only selects the clip/lock prologue | none | corrected | `P2_CODE_COUNT=3015b0`: 266 hits in 14 s, all with `ret=0x405d623f` (docs/BOOTLOG.md (ca)) |
| Front end presents the intro | not the draw path: `MainWidget::Draw` runs 266 times in 14 s; it submits command type 3 to `[this+0x178]->vt[0x28]` while the app stays in state 2 | whether `[+0x178]`'s `vt[0x28]` consumes type 3, and why state 2 never leaves | open, next pass counts the receiver | `[gate] sw90_48=0` in every sample; 52,801 fault(s) elsewhere on page 0x40301000 |

## Sweep 2026-12-10 (cb) — the draw submission's receiver and the empty frame

`python3 tools/ref_search.py 'CB_COLOR0_BASE'`: Kyty `source/emulator/src/Graphics/Graphics.cpp:1018`,
bbport `gpu/gcn/regs_targets.h:124` and `gpu/third_party/gcn/include/gcn/si_ci_vi_merged_offset.h:462`, fpPS4
`tools/gfx6_chip/si_ci_vi_merged_offset.h:462`, opengnm `src/drawcommandbuffer.c:744`,
orbital-qemu `hw/ps4/liverpool/lvp_gfx_framebuffer.c:233`, shadPS4
`src/core/devtools/gcn/gcn_context_regs.cpp:48`. All of them name the register; none writes a target back to
guest memory. **NOT COVERED** by EmuFive, OrbisGL, PopCapFramework, Ryty, liborbis, obliteration,
oosdk_libraries, opengnm-stack, peggle2recomp, resogun-recomp, uplift, vulkan-ps4.
`python3 tools/ref_search.py 'render target tiling writeback'`: **NOT COVERED** by all twenty checkouts.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Front end presents a black frame | the port executes composition into a host target only and never writes the result into the guest's `CB_COLOR0_BASE` surface, so every chained draw samples zeros (`0x1f8890000`, `0x1f9bf8000` decode to 0 non-black) | a render-target writeback in the surface's format and tiling | open, wall measured | flips 5 and 300 dump byte-identical all-black buffers, sha256 `a2f5c083…`, 0 non-black pixels (docs/BOOTLOG.md (cb)) |
| Is the draw submission dropped? | no: `0x4033e720` forwards it to `vt[0x68] 0x402fb300` whenever controller `+0x18 != 0`, and that gate never closed | none | measured, not the wall | 1471 forward hits, 0 early returns, 56,410 faults elsewhere on page `0x4033e000` |

## Sweep 2026-12-10 (cd) — the colour-target address form

`python3 tools/ref_search.py 'aperture 256-byte unit GPU address'`: **NOT COVERED** by ChonkyStation4, EmuFive,
GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm,
opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4. The 256-byte-unit form
is this title's own register convention, already encoded in `p2_unit_byte_address` in
`src/runtime/modules/libgnmdriver.c`; the fix makes the composite path use the same form.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Composite surface stays empty | the offscreen composite path resolved `CB_COLOR0_BASE` as the raw word, which also resolves, so writes landed in a wrong mapped region (`0xf9bf8000` had 262,144 non-zero bytes through the restored form; `0xf8890000` had 0) | none | fixed, unit-tested, guest-verified resolution | `[compose] offscreen target: cb 0x1f88900 -> 0x1f8890000 (256-byte-unit form) resolves`; docs/BOOTLOG.md (cd) |
| Presented frame still black | the composite draws sample atlases that hold no bytes and carry colour `ff000000`; `0x1e6138000` / `0x1e7138000` decode to 0 non-black | where the title uploads its textures | open, next measurement | `frame-0000.png` 0 non-black pixel(s); `[xform] draw #9: ... colour attribute ff000000` |

## Sweep 2026-12-10 (ce) — the draw-census and the screen manager

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `per-draw constant cursor context 0x102` | none | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4 |
| `widget layer composite copy previous frame` | none | the same twenty checkouts |

Nothing was copied. The (target, texture) census in `src/runtime/modules/libgnmdriver.c` is this port's own
instrument, and no reference implements this title's compositor or screen-manager state.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Presented frame is black | the guest submits only fills and surface-to-surface copies: four (target, texture) pairs in a whole run, and no draw binds the atlases `0x1e6138000` / `0x1e7138000` (483,119 and 650,934 non-zero bytes present) | the guest's screen-manager transition | open, census implemented and unit-tested | `[pair]` four lines, all `dfmt 10 1920x1080` surface pairs; `frame-0000.png` 0 non-black, sha256 `a2f5c083…` |
| Screen transition never starts | `[gate] present screen mgr ... pstate(0x8)=-1 timer(0x40)=0x0 elapsed=0.000`; `sw90_48=0`, app state 2 | next measurement: the writer of the screen's `+0x8` | open | `src/runtime/modules/libvideoout.c:2117-2131`, `src/boot/boot.c:2994-3016` |
| Intermittent `SIGSEGV` at guest `0x18317` | null call after `sceNetCtlGetInfo(14)`; one run in five | unknown | open, recorded | `[boot] SIGSEGV: address 0x0 ... rdi 0xdddddddddddddddd`, two reruns exit 0 |

## Sweep 2026-12-10 (cf) — the screen manager's transition rule

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `screen manager pending transition install screen` | none | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4 |
| `loading pump gate mLoaded setLoaded` | none | the same twenty checkouts |

Nothing was copied. The transition rule (`p2_screen_mgr_transitioning`) is this port's own code, derived from
the guest's screen-manager update `0x402ad300` as recorded in `src/runtime/modules/libvideoout.c`.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| "Transition timer stuck at 0" | the `[gate]` line read the pending screen's fields even when `[screen_mgr+0x80]` was 0, printing initialisers `-1 / 0 / 0.000` | none | fixed, unit-tested, guest-verified output | `[gate] ... has no transition pending (0x80=0); current(0x90)=... raw(+0x8)=...`; `ctest` case `screen_mgr` |
| Presented frame is black | `[app+0x6ee]` stays 0: its only writer `0x40179012` sits in `0x40178cd0`, whose only caller `0x40178c70` has one call site, `0x402f5c2d` in the screen "enter" slot `0x402f5be0`, reachable only from app state 4, which needs the same byte | the guest's pending-screen request (`0x402df5d0(app, 0x40c303b8)`) | open, circle named end to end | `[app] ... loaded(0x6ee)=0`, gate `A=0`; four (target, texture) pairs; frame 0 non-black |
| Blocked draw thread (alternative) | none - ruled out | - | closed | `P2_BREAK_GUEST=4039ea30` -> `ret=0x4039d92b` in `Run`; tid at timeout in `sceKernelUsleep(0x36b0)` from `0x39e6d3`; `run699=1` |
| Intermittent `SIGSEGV` at guest `0x18317` | null call after `sceNetCtlGetInfo(14)` | unknown | open, still recorded from (ce) | one run in five; reruns exit 0 |

## Sweep 2026-12-10 (cg) — the title phase and the store controller

| Pattern | Hits | NOT COVERED |
| --- | --- | --- |
| `state controller phase message` | none | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4 |
| `store state controller` | none | the same twenty checkouts |

Nothing was copied. The phase/countdown protocol (`0x403514a0` reading `[ctl+0x34]`, the raiser
`0x40353900` at vtable slot `0x1c8`) is this title's own code; the reference checkouts carry no
equivalent state controller.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Front-end screen never installs | the TitleStateController phase `+0x1c` is 0; its only raiser `0x40353900` (slot `0x1c8`) is never dispatched, the type-1 message that arrives is refused by `[ctl+0x34] = -1`, and the model dword `[ctl+0x68]->[0]` is 0 | the type-`0x1f`/`0x1c` message producers, which are dead code in this image | open, measured end to end | `[title] phase(1c)=0 cd(34)=-1 modelState(0)=0 open=0`; `P2_BREAK_GUEST=40351370,403514a0` hit, `40353900` not; `P2_CODE_COUNT=40305180` 0 with 111 faults elsewhere |
| `+0x98` subsystem never started | it is the `StoreStateController` (vtable `0x40c36920`), not the loading subsystem; its start `0x403467e0` and override `0x40349150` measure 0 | none: the store is not on the title path | closed as a title-path lead | `P2_DUMP_VT=40c36920` → `name=StoreStateController`; `P2_SCAN_FN=40349150` → `held at 0x40c36978` |
| `P2_CODE_COUNT` dies on a crossing fetch | an instruction starting in the page before the armed page faults at the page's first byte while RIP is outside it, so the handler's RIP test missed it | none | fixed, unit-tested, guest-verified | `P2_CODE_COUNT=406d07e0`: exit 0, `0 hit(s)`, `405 instruction(s) crossed ... stepped, not counted`; `ctest` case `scan` |

## Sweep 2026-12-10 (ch) — the screen manager's starter

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `screen manager next screen factory lookup by name` | none | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4 |
| `screen install message type 9 handler` | none | the same twenty checkouts |

Nothing was copied. The `mgr_state(0x50)` field added to the `[gate]` line is this port's own instrument.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| No screen can be installed | the screen manager's starter `0x402f61d0` never runs, so `[manager+0x50]` stays 0 and the type-9 install message is refused by the guard at `0x402f6397` | the caller of `0x402f61d0` (a vtable slot, not a direct call) | open, starter proven dead with two breakpoints | `mgr_state(0x50)=0`; `P2_BREAK_GUEST=402f6267` 0 hits and `=402f6242` 0 hits |
| Presented frame is black | follows from the row above: no screen -> `0x402f5be0` never runs -> `[app+0x6ee]` stays 0 -> app stays in state 0 | - | open | `[app] ... loaded(0x6ee)=0`; four (target, texture) pairs; 0 non-black pixels |
| Port-served value in state 0's compared path | none exists - measured | - | closed | state 0 compares only `[app+0x6ee]`; its writer chain calls only guest code (`0x402df5d0`, `app->0x30->vt[0x28]`, `app->0x920->vt[0x28]`) |
| Intermittent `SIGSEGV` at guest `0x18317` | null call after `sceNetCtlGetInfo(14)` | unknown | open, still recorded | one run in five; reruns exit 0 |

Correction recorded in this sweep: `[controller+0x60]` (`ctl60` in the `[gate]` line) is an **interior
pointer**, not the screen manager's object base - its word 0 is `0x43800000780`, not an image vtable. The
`+0x8`/`+0x40` values printed by (cf) therefore describe a pointer's inside, and the `[gate]` line now says so
when the vtable check fails. The `+0x50` state word is read directly and is unaffected.

## Sweep 2026-12-10 (ci) — `ChangeProfileState` and the repaired scan

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `ChangeProfileState push screen` | none | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4 |
| `function pointer table scan broken gate` | none | the same twenty checkouts |

Nothing was copied. The class name in this sweep is the guest's own RTTI, read by the repaired `P2_DUMP_VT`.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| `P2_SCAN_FN`/`P2_DUMP_VT` printed nothing alone | both sat after `app_state_probe()`'s `if (!on) return;`, where `on` is `P2_APP_STATE` | none | fixed and guest-verified | `P2_SCAN_FN=402f61d0` alone prints `held at 0x40c2f888`; `P2_DUMP_VT=40c3b540` alone prints `name=N4Sexy16OrbisProfileDataE`; `src/runtime/modules/libvideoout.c:1263-1276` |
| Owner of `0x402f61d0` unknown | it is `ChangeProfileState`'s vtable slot `0x58` (vtable `0x40c2f830`), not a screen manager | the state machine that calls slot `0x18`/`0x58` | identified | `P2_DUMP_VT=40c2f830 name=ChangeProfileState`; `P2_SCAN_FN=402f61d0` one live slot at `0x40c2f888` |
| Presented frame is black | the state that would push a screen is never attached or never started; `[app+0x6ee]` stays 0 | the caller of slot `0x18` on this state | open | four (target, texture) pairs; 0 non-black pixels; `[app] loaded(0x6ee)=0` |
| Intermittent `SIGSEGV` at guest `0x18317` | null call after a `_ZdlPv` answer; `rip 0x40018317` | unknown | open, still recorded | seen once in this pass's runs; other runs exit 0 |

## Sweep 2026-12-10 (cj) — the loading thread and the app's loading byte

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `loading thread start finish load pump` | none | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4 |
| `app loading byte state machine splice` | none | the same twenty checkouts |
| `module startup wait for load flag` | none | the same twenty checkouts |

Nothing was copied. The loader's thread body and its tail are the guest's own code, named by the image's own
strings (`FinishLoadThreadProc` at `0x40950a2c`, `Group %s failed to load` at `0x40950a41`), and the edge
instrument is this port's own.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| "the loading flag is never set" | it is set, about 15-20 s into a run; the `[app]` line sampled it once a second and every run since (ch) ended before the store | none: the edge is read on the present path now | fixed, unit-tested, guest-verified | `[app] present loading edge 0x0 -> 0x101 (load finished) at flip 397`; `P2_CODE_COUNT=40179012` hits once with `rax` = the app; `ctest` case `app_loading` |
| Gate term `D` (`app+0xb8e == 0`) | the byte has one writer in the image, the `App` ctor `0x40176477 movb $0x1,0xb8e(%rbx)`, so `D` is 0 in every run | none | measured, closed as a lead; supersedes the `is_in_background_execution` reading of (lh) | `[gate] ... D=0(b8e: only the App ctor 0x40176477 writes it, so D cannot be 1)` |
| No screen is installed after the load | the gate needs `C` (the current screen's `vtable[0x40]()`) and `module+0x30` is 0; the attach helper `0x402f61a0` and the starter `0x402f61d0` are never called, measured at 30 s | the store that clears `module+0x30` | open | `A=1 B=1 E=1 C=0 D=0 screen=0x0`; `P2_CODE_COUNT=402f61a0` 0 hits with `109 fault(s) elsewhere` |
| Presented frame is black | follows from the row above: no screen -> no drawing path beyond the atlas composite | - | open | four (target, texture) pairs; 0 non-black pixels |
| Intermittent `SIGSEGV` at guest `0x18317` | null call after `sceNetCtlGetInfo(14)` | unknown | open, still recorded | not seen in this pass's runs; reruns exit 0 |

## Sweep 2026-12-10 (ck) — the controller's start/stop/install contract

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `screen module stop detach install latch` | none | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4 |
| `module registry start stop screen entry` | none | the same twenty checkouts |

Nothing was copied. The contract is the guest's own class (`InitStateController`, vtable `0x40c2ef80`) and
every address in the table below is one of its own slots.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| "the screen is cleared after the load" | it is a **legitimate stop**: router `0x4080731d` -> stop slot 0x20 `0x4033e6f0` -> detach slot 0x60 `0x402ecf80` -> store `0x402ecf9c`, which also clears the started byte `+0x18` | none: no HLE answer is on the path | measured, closed as a spurious-clear hypothesis | `P2_WATCH_SCREEN=2`: the only two writes to `module+0x30` are `0x402ed02b` (install) and `0x402ecf9c` (stop) |
| No replacement screen | the install handler is **reached** (428 hits in 28 s with `[msg+8] == 1`) but its body returns at `0x402ecffd` because the latch `+0x3c` stays 1; only start (slot 0x18 -> reset slot 0x58) clears it, and start is not called again | the front-end screen object | open | `P2_CODE_COUNT=402ecff0` 428 hits, one write to `+0x30`; `P2_CODE_COUNT=4033e6c0` 6 hits, none after the stop |
| Front-end screen never created | `0x402f7d80` never runs, so the router has no entry to start | the app step that creates it | open | `P2_CODE_COUNT=402f7d80` 0 hits with `21 fault(s) elsewhere` |
| Gate term `C` reported as 0 | `C` is a call (`screen->[8]->vtable[0x40]()`); the probe initialised it to 0 and never made the call, so an unevaluated term read as a closed gate | none | fixed, unit-tested, guest-measured | `[gate]` now prints `C=?`/`gate=?` when unmeasured; with `P2_BREAK_GUEST=402eceb8` the guest's own call site returns `al=1` while `[module+0x30]` is a live screen over 1640 gate entries; `ctest` case `gate_terms` |
| Intermittent `SIGSEGV` at guest `0x18317` | null call after `sceNetCtlGetInfo(14)` | unknown | open, still recorded | not seen in this pass's runs |

### Sweep 2026-12-10 (cl) — the manager record's own state

`python3 tools/ref_search.py 'registry record show hide entry state'` and
`'screen record current index want id'`:

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `registry record show hide entry state` | none | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4 |
| `screen record current index want id` | none | the same twenty checkouts |

Nothing was copied: the record fields (`+0x8`, `+0x18`, `+0x34`, `+0x38`, `+0x48`) belong to the guest
class `InitStateController`, and no checkout carries that class.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Router loses the replacement screen | the router is handed an **armed** record (`show=1`, `e8=0x80`, `want=0`); the real deadlock is ordering: `A` (app loaded, `+0x6ee`) turns 1 in the same frame that `module+0x30` is cleared, and the gate `A && B && ((C\|D) && E)` then never sees a live screen, so the app stays in state 0 and the front-end creator is never reached | nothing arms the next screen before the loading controller detaches | open, hypothesis "unarmed entry" closed | 26 s run: flip 58 `A=0` + live screen, flip 581 `A=1` + `screen=0x0`; record `e8=0x80 e18=0x..3a40 want=0 e38=0x40c2f000 e48 1->0 show=1`; `0x402f7d80`/`0x408089e0`/`0x402f7bd0`/`0x40809ea0` all 0 hits |
| Install handler refused | unchanged from (ck): latch `+0x3c` stays 1, only the start slot clears it | the ordering above | open | `0x402ecff0` hits do not pass `0x402ecffd` |

### Sweep 2026-12-10 (cm) — the load-finished step and the switch's pending queue

`python3 tools/ref_search.py 'pending record show callback queue'` and
`'switch update pending screen record'`:

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `pending record show callback queue` | none | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4 |
| `switch update pending screen record` | none | the same twenty checkouts |

Nothing was copied: the load-finished thread (`0x40178dc0`), its post-load setup (`0x401790b0`) and the
switch update (`0x402fa9fd`) are the title's own code, and no checkout carries an equivalent.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| "the post-load step never fires" | **closed, false**: the load thread runs, resolves every group, runs `0x401790b0` and sets `A = 0x101` at `0x40179012` | none | closed | `P2_CODE_COUNT=401790b0` 1 hit, `P2_CODE_COUNT=40179012` 1 hit, no `Group %s failed to load` line |
| "the switch has no armed replacement" | **closed, false**: the pending pair `[sw+0x1b8]`/`[sw+0x1c0]` is non-empty and armed (`p8=0x40300240`, `p18` set) on every sample, and the show callback at `0x402faff0` runs | none | closed | 26 s run `[sw] present pending ... armed=1` at flips 0..880; `P2_CODE_COUNT=40300240` reports the callback |
| Screen still not live past the edge | the router moves its own table (`router+0x10`, stride 0x90) away from the loading record while the switch's queue (stride 0x68) stays armed: two different tables | the router's id change | open | `module+0x30` 0 past the edge, `C=0`, frame black |
| `swmode(0x220)` read as app state | `0x402fafc8` clears that word every switch update; it is scratch | none | fixed in (cm) | disassembly plus the printed samples |

### Sweep 2026-12-10 (cn) — the router's id move and its destination record

`python3 tools/ref_search.py 'screen router id move table record'` and
`'record armed show gate screen'`:

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `screen router id move table record` | none | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4 |
| `record armed show gate screen` | none | the same twenty checkouts |

Nothing was copied: the router (`0x408072d0`), its selector (`0x40806f90`) and the record table are the
title's own code, and no checkout carries an equivalent.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| "the new record is unarmed" | **closed, false**: the router moves to id 1 at flip 396 and `table+0x90` has `r8=0x403002a0`, `r18` set, so `0x40807333` takes the show branch | none | closed | `[rt]` samples: id 0 shown=1 before, id 1 shown=1 after; `P2_BREAK_GUEST=40807325` gives `rbx=1` |
| Install requests never reach the shown record | every `0x402ecfe0` hit has the same `rdi` (the id-0 manager) and `ret=0x40806ada`; the id-1 destination is never addressed | the dispatcher's target index | open | `P2_CODE_COUNT=402ecfe0 P2_CODE_COUNT_PEEK_REG=rdi`, constant receiver across hits |
| Old screen always discarded on an id change | the record's `+0x38` is its second vtable (`0x40c2f000`, non-zero), so the hide half at `0x40807310` is always armed | none | measured | `0x408072fa`-`0x4080731d` plus the record fields from (cl) |
| `+0x3c` latch | unchanged | the start caller | open | body still returns at `0x402ecffd` |

### Sweep 2026-12-10 (co) — `__stack_chk_guard` as a data object

`python3 tools/ref_search.py '__stack_chk_guard data export'` and `'data import GOT slot address'`:

| Pattern | Hits | Not covered by |
| --- | --- | --- |
| `__stack_chk_guard data export` | none | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4 |
| `data import GOT slot address` | none | the same twenty checkouts |

The NID-to-name mapping is GPCS4 `SceModules/SceLibkernel/sce_libkernel_export.cpp:14` (it lists
`0x7FBB8EC58F663355` as `__stack_chk_guard`); no code was copied.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Guest stack canary was stub bytes | libkernel `__stack_chk_guard` was imported as a call thunk, so a `-fstack-protector` frame saved our stub's first eight bytes as the canary | none | fixed in (co) | the `[reloc] data import libkernel 0x7fbb8ec58f663355 ... not implemented` line is gone from a fresh boot; 7 of 8 data-import lines remain (all libc) |
| Seven libc data imports unresolved | `_Stderr`, `Need_sceLibc`, `_ZSt21_sceLibcClassicLocale` are deliberately thunks (no measured shape; a read watchpoint never fired), and four NIDs (`0xe4f7ea5016907f88`, `0xc2247eac871b9e57`, `0x4d57db7f5b17b740`, `0x150f4d15b0476f96`) are named by no checkout | a measured read of each slot | open, unchanged | boot log counts |
| Screen deadlock (top blocker) | parked by owner decision; install traffic still addresses the id-0 manager | host-driven guest call or guest-state write, both forbidden | open, unchanged | see (cn) |

### Sweep 2026-12-10 (cp) — one manager record only

`python3 tools/ref_search.py 'screen manager table single record'` and
`'install next screen record create'`: **NOT COVERED** by all twenty checkouts (ChonkyStation4, EmuFive,
GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries,
opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4).

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Install cannot be routed to the shown screen | **the destination does not exist**: the manager's table holds one record (walk-back `base == self`, `index 0`), and the next 0x90 block's `+0x30` is 0, so there is no second controller with a start or install slot | the construction of the second screen manager | open, and (a) the delivery fix is ruled out | `P2_INSTALL_TRACE=1` lines: `base 0x563a37a1ea30 index 0`, `nv 0x0 slot68ptr=0` |
| Second manager never constructed | unknown; the switch builder adds two objects (`0x4033e930` at `0x402fa9e2` and `0x402fa9f1`) and the front-end creator `0x402f7d80` never runs | the object built by `0x402f80c0` | open | next measurement in the BOOTLOG entry |
| `+0x3c` latch | unchanged | the start caller | open | body still returns at `0x402ecffd` |

### Sweep 2026-12-10 (cq) — the manager's start/install contract

`python3 tools/ref_search.py 'screen manager start slot reset latch'` and
`'install screen object replace current'`: **NOT COVERED** by all twenty checkouts.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Screen discarded after the load edge | the app stops sending the manager's start, so the latch `+0x3c` stays 1 and every later install is discarded at `0x402ecffd` | none | **fixed in (cq)**: the runtime delivers the start (`0x4033e6c0`) and then the app's own id-1 install | `[screen]` line shows `0x38=0 0x3c=0` after the start and a stored screen at flip 419; 18 of 20 samples live past the edge |
| Install body never entered past the latch | same | none | **fixed in (cq)** | `P2_CODE_COUNT=402ecff0` hits with `rdi` = the manager |
| Gate term `C` is 0 | `screen+8` (the sub-object the gate calls at `vtable[0x40]`) is null | the screen's own resource | open | 12 samples `sub=0x0`, 8 unmeasured |
| Presented frame is black | no draw reaches the presented surface from the restored screen | the composition path | open | `--frames 2`: 0 of 2,073,600 pixels non-black, both frames |
| Second manager record | **ruled out**: there is none (one manager, installs replace `module+0x30`) | none | closed, corrections to (cp) | `P2_INSTALL_TRACE` walk-back: `base == self`, next block `+0x30 == 0` |

### Sweep 2026-12-10 (cr) — the screen's sub-object after a detach

`python3 tools/ref_search.py 'screen sub object attach create view'` and
`'install screen activation notify app'`: **NOT COVERED** by all twenty checkouts.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Nothing renders through the installed screen | the install stores the provider's screen at `0x402ed02b`, but that screen's `+8` sub-object is 0, so `0x402ed033` jumps to `0x402ed061` and the activation `call *0x30(vt)` never runs | a constructor for the `0x40c41170`-class sub after a detach | open, deeper than the latch | store measured at `rax=0x560a36136920` with `sub=0x0` in the same run |
| Sub destroyed by the tear-down | `0x402ecf80` calls `[screen+8]->vt[0x38]()` and stores 0 to `module+0x30`; the provider keeps handing back the same screen | same | open | disassembly plus (cl) write watch |
| "The install message is routed to id 0" | **ruled out**: the dispatch at `0x40806ada` carries ids 5, `0x23`, 3 - never 1; the install arrives through the app's own vtable call | none | closed in (cr) | `P2_CODE_COUNT_PEEK_REG=rsi` message dumps |
| "The front-end resource set never runs" | **ruled out**: `0x403d26c0` runs (3 hits, `ret` 0x40179211/0x401792f7/0x401793e3) from the post-load step | none | closed in (cr) | `P2_CODE_COUNT=403d26c0` |
| Screen discarded past the load edge | fixed in (cq) | none | fixed | `[screen]` line, 18 of 20 samples live |

### Sweep 2026-12-10 (cs) — the sub-object contract and the compose source

`python3 tools/ref_search.py 'data_format tiling texture decode zero'` and
`'screen view sub object rebuild detach'`: **NOT COVERED** by all twenty checkouts.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| `screen+8` stays null after an install | the detach `0x402ecf80` destroys the sub (`call *0x38(vt)`) and drops the screen; the provider keeps returning the same object at `[+0xd0]`, so a legal re-install needs a **fresh** screen and none is built | the store that replaces `[provider+0xd0]` | open | detach disassembly; install store `rax=0x560a36136920` with `sub=0x0` |
| Presented frame is black | the 1920x1080 surface the presentation samples (`0x1f9bf8000`, data_format 10, tiling 0) decodes to **0 non-black samples**, while a 4096x4096 tiled atlas decodes 173,784: the surface has no content | guest rendering into that surface, or a `data_format 10` decoder | open, and separate from the screen object | `[compose]` lines from a 20 s boot and from `--frames 2` |
| Activation `*0x30(vt of sub)` never reached | consequence of the null sub; `0x402ed038` is a real guest call site, not a stub | the fresh screen | open | disassembly of `0x402ecff0`-`0x402ed061` |

### Sweep 2026-12-10 (ct) — the present buffer's content

`python3 tools/ref_search.py 'present buffer uniform black clear compose copy'` and
`'frame buffer non black pixel measure'`: **NOT COVERED** by all twenty checkouts.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| "Decoded output never reaches the presented surface" | **ruled out**: the copies run every flip (`01f9bf80 -> 01f88900 -> 01fb1600`, 8100 KB each) and the presented buffer is one uniform black clear, so the chain has no content to lose | none | closed, corrects (cs) | `[copy]` trace rows plus `P2_FLIP_EVERY=10` measurements at flips 200/210/220 |
| Presented frame is black | the guest's only visible layer is a black clear (`row-fill` from a null source); the 173,784 non-black samples are the 4096x4096 atlas texture, not a frame | front-end content, i.e. the screen's sub-object | open | same measurements |
| `screen+8` re-install impossible | the detach destroys the sub (`0x402ecf99`) and drops the screen (`0x402ecf9c`); the provider keeps returning the same object at `[+0xd0]` and no store replaces it | a fresh screen from the provider | open | disassembly plus every install sample |

### Sweep 2026-12-10 (cu) — target address resolution

`python3 tools/ref_search.py 'guest surface address resolution 256 byte unit aperture tag'` and
`'render target resolve mismatch fill layer zero'`: **NOT COVERED** by all twenty checkouts. The
mapping tag sits in bits 40-47 of a direct-memory pointer, which a 32-bit unit word cannot hold;
shadPS4 CUSA00743 v01.00 never truncates a resolved 64-bit guest address, so there is no `file:line`
to cite for the pattern — the rule is "do not truncate".

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Rasterized draws never appeared in any surface | `compose_try` resolved an offscreen/fill target with `(uint32_t)cba`, which strips the mapping tag; `xf_resolve_gcn` then answered a different, still-mapped extent than the copy's source read | none | **fixed (cu)** | `[tscan]` before/after: `obj 0x6001bf800000` vs `src 0x6001f9bf8000 [00000000]` becomes both `0x6001f9bf8000`, `src [ff000000]` |
| Presented frame is black | the frame holds only a `0 0 0 1` clear and identity copies of it; no draw samples the atlas (`431` scans, all `0 non-black`; `173,784` atlas samples are a load-time decode) | front-end art draws, i.e. the screen's sub-object | open, narrowed | `[tscan]` line per draw plus 190 flip measurements |
| `screen+8` never returns | the detach destroys the sub (`0x402ecf99`) and the provider never replaces `[+0xd0]` | a fresh screen | open | disassembly plus install samples |

### Sweep 2026-12-10 (cv) — a draw that needs a surface being decoded

`python3 tools/ref_search.py 'texture decode worker thread draw waits instead of skipping'` and
`'guest atlas upload decode cache before sampling'`: **NOT COVERED** by all twenty checkouts. Every
reference decodes inside its GPU layer and blocks the sampler: shadPS4 CUSA00743 v01.00's
`gpu/texture_cache.cpp` decodes on the sampling path, so no draw is ever skipped for a pending decode.
Nothing in the checkouts has a worker decode that a draw joins.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| The draw that first uses a surface was dropped for its frame | `compose_atlas_prepare` returned `-2` right after starting the worker, so the frame drew nothing from that surface and this engine never re-submits the draw | none | **fixed (cv)** | `refused this frame` 7 -> 0 in a 45 s run |
| Presented frame black | **closed (cv)**: the art arrives after the 20 s window every earlier probe used | none | closed | `flip #395`: 1,073,256 non-black, 15,124 distinct colours, from `T# 0x01e61380 -> cb 0x01f88900` |
| App never enters the front end | `mode(0x220)=1`; the gate needs `sub->[+0x40]==0` (C), the provider's `+0x88` (E) and the app's own flag at the same time; `sub` is populated right after the install and detached later | the screen+8 / provider +0xd0 path | open | `[gate]` samples with `subvt=0x40c41170`, `Cfn=0x40625960`; break at `0x402eceb8` gives `rax` low byte 1 |

### Sweep 2026-12-10 (cw) — the batch's strip order, and a guarded-page write watch

`python3 tools/ref_search.py 'triangle strip quad batch vertex order UI'` and
`'write watch read-only page fault single step'`: **NOT COVERED** by all twenty checkouts. No
checkout carries a UI batcher's strip order, and none has a guarded-page write watch.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| The presented frame is not the scene | `quad_exec()` draws one quad per draw, so a multi-quad UI batch paints the union rect with the union UVs: the atlas page instead of the title screen | the batch's own vertex order | open, measured | `frame diff:` port 1,745 colours best / 0.0 % median lit vs reference 1,449 / 100.0 % |
| Drawing every quad with a two-vertex stride | tried and reverted: 454 of 454 sampled flips black, 149 flips in 45 s (3.3/s) | the real stride | ruled out | same run |
| A guarded-page write watch killed the run | `p2_watch_write_obj()` protected every page of the span but the handler matched only the first, so a store into the second page became a fatal SIGSEGV | none | **fixed (cw)** | `[boot] SIGSEGV` 1 -> 0, and the armed object's stores now reported |
| The app is held at `mode(0x220)=1` | `0x403000ed cmpl $0x1,0x1c(%rdi)` on `[app+0x88]`; that word is written only by the object's own reset `0x40350cfb movq $0x0,0x1c(%r14)`, and its advance methods `0x40353320`/`0x40353420` never run | the controller's driver | open | 14 samples `phase=0`; 0 hits at both advance entries (SILENT) |

### Sweep 2026-12-10 (cx) — the draw's own vertex window, and the budget that dropped the frame

`python3 tools/ref_search.py 'VGT_INDX_OFFSET vertex index offset draw index auto'`,
`'vertex offset from context register before draw auto'`,
`'the draw that fills the surface the presenter copies from is not budget limited'` and
`'composition byte budget skip draw presented surface'`: **NOT COVERED** by all twenty checkouts. No checkout
carries a per-draw base vertex index for `DrawIndexAuto`, and none has a composition budget that decides which
draws of a frame run.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| The frame is the atlas page, not the scene | record 0 of each V# holds an earlier full-target scaffold (UV 0..1), so a draw that reads record 0 paints the whole atlas | the V# base of each draw | open, measured | `[vbd] #18184`: records 328..333 are a sprite (0,0)-(1781,1080) via UV (0.208,0.323)-(0.373,0.422); records 0..3 are the scaffold |
| Reading each draw at `ctx[0x102]` (GCN `VGT_INDX_OFFSET`) | tried and reverted: 230 frames, 0 coloured, best 1 colour, 0.0 % median lit; with `P2_GPU_COMPOSE_BUDGET_MB=400` the presented buffer's every pixel is `00000000` (never written) | the V# base the guest actually binds | ruled out | two 45 s runs, `tools/frame_compare.py` |
| The draws that build the presented surface were dropped | the byte budget refused them because `xf_present_source()` never learned the surface the presenter *reads* (it is learned from draws that *sample*) | none | **fixed (cx)** | `presented -1 present_source 0 budget 0` before; 14 atlas draws reach `quad_exec()` after (0 before) |
| The atlas draws are refused once they run | the guest's viewport registers are all zero for those draws, so `quad_prepare_from()` returns 0 | the draw's own viewport | open, new stop | `[quad] draw #50: no quad from own window [0,4) (verts 6, target 1920x1080)` |

### Sweep 2026-12-10 (cy) — the zero-viewport test, and the viewport a guest never wrote

`python3 tools/ref_search.py 'viewport registers zero written draw refused PA_CL_VPORT'` and
`'fallback viewport from constant matrix and target size'`: **NOT COVERED** by all twenty checkouts.
Each reference feeds the guest's viewport straight to its own rasteriser state, so none needs to know
whether a register was *written* or merely still zero, and none substitutes a viewport for a draw
whose registers hold a descriptor.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Front-end batch draws refused with "no quad from own window" | `quad_prepare_from()` tested `xf_ctx_range_written(0x10F)` against values it had just read from the `0x210F` window, so a draw whose 0x10F words are a descriptor (0xC0016900) and whose 0x2xxx copy is unwritten was refused as "a zero viewport the guest wrote" | none | **fixed (cy)** | `no quad from own window` 6+ -> 0; `[ui] #130 ... covers 1 quad (0,0)-(1920,1080)` (was `covers 0 quad (0,0)-(0,0)`); 140 of 221 dumped frames coloured (was 122 of 217) |
| The presented frame is still the atlas page | each draw is read from record 0 of its V#, which holds an earlier full-screen quad | the V# base the guest binds | open | (cx) `[vbd]` window at `ctx[0x102]` holds the sprite, record 0 the scaffold |
| The atlas draws reach the executor only rarely | 8 dfmt-37 draws reached `quad_exec()` in a 20 s run; the rest are dropped at the budget gate | the draw's own target vs the presenter's source | open, measured | `[route]` gate line of (cx) plus the `own window` count |

## (cz) the draw's vertex window and the picture, 2026-12-10

**Sweep 1.** `python3 tools/ref_search.py 'VGT_INDX_OFFSET base vertex index draw'`
- **NOT COVERED** by: ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport,
  fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu,
  peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4.

**Sweep 2.** `python3 tools/ref_search.py 'R_028408_VGT_INDX_OFFSET'`
- `opengnm`: `include/pm4/amdgfxregs.h:4169` — `#define R_028408_VGT_INDX_OFFSET 0x028408 /* gfx7, gfx8 */`
- `shadPS4`: `externals/mesa-kosmickrisp/externals/mesa/src/gallium/drivers/r600/evergreend.h:2014` and
  `.../r600/r600d.h:2974` — the same address.
- **NOT COVERED** by: ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport,
  fpPS4, liborbis, obliteration, oosdk_libraries, opengnm-stack, orbital-qemu, peggle2recomp,
  resogun-recomp, uplift, vulkan-ps4.

**What the sweep means.** The register's address is agreed by two references. Neither reference
decides *when* a draw's vertices must be read from it, because both bind a vertex buffer that the guest
re-issues rather than carrying a per-draw base: the rule is this port's own, and it measured inert
(`0.00 %` of pixels differ between the rule and record 0 over 104 common flips), so record 0 stays.

| Blocker | Root cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| The scene's sprites land in the wrong places | a 6-vertex draw is painted from its first four vertices, so the quad is the union of the strip with one wedge across the target | the draw's primitive type and vertex order | open, measured | frame: 29,359 colours, white triangle over the lower right; **NOT** the vertex base (A/B pixel-identical) |
| The vertex window | `VGT_INDX_OFFSET` = context `0x102` is the draw's base vertex, but at the scene's draws it reads `0`, so record 0 is already the draw's own window | none | **closed (cz)** | `[own]` probe: `ctx[0x102]` = 0 at the scene draws; A/B `0.00 %` |

## (da) the draw's primitive type, 2026-12-10

**Sweep 1.** `python3 tools/ref_search.py 'PrimitiveType TriangleList TriangleFan TriangleStrip'`
- **NOT COVERED** by all twenty checkouts.

**Sweep 2.** `python3 tools/ref_search.py 'TriangleFan = 5'`
- `shadPS4`: `src/video_core/amdgpu/regs_vertex.h:17`
- `bbport`: `gpu/gcn/regs_geometry.h:21`
- `resogun-recomp`: `gpu/shadps4/video_core/amdgpu/regs_vertex.h:17`
- **NOT COVERED** by: ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, fpPS4,
  liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
  uplift, vulkan-ps4.

**What the sweep decided.** Three references agree on the enum this port needed:
`TriangleList = 4`, `TriangleFan = 5`, `TriangleStrip = 6`
(`third_party/refs/shadPS4/src/video_core/amdgpu/regs_vertex.h:11`, GPL-2.0-or-later). The port reads
it for behaviour and copies no code.

| Blocker | Root cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| The white band across the frame | a six-vertex triangle list was painted as a fan over its first four records, so one triangle was the wrong shape | `VGT_PRIMITIVE_TYPE` | **fixed (da)** | 24.1 % of the scene frame's pixels changed, colours 29,359 -> 28,700, the band is gone; 58.1 flips/s, rc 0 |
| One white triangle, bottom-left | the draw that paints it is not identified yet | the draw's own tint and records | open, measured | the corner triangle is still in the scene frame |

## (db) the bottom-left white triangle, 2026-12-10

**Sweep 1.** `python3 tools/ref_search.py 'VGT_PRIMITIVE_TYPE PRIM_TYPE TRILIST'`
- `opengnm`: `include/pm4/amdgfxregs.h:7387` `R_030908_VGT_PRIMITIVE_TYPE`, with
  `:7395 V_030908_DI_PT_TRILIST 4`, `:7396 V_030908_DI_PT_TRIFAN 5`,
  `:7397 V_030908_DI_PT_TRISTRIP 6`.

**Sweep 2.** `python3 tools/ref_search.py 'V_030908_DI_PT_TRILIST'`
- `opengnm` only; **NOT COVERED** by the other nineteen checkouts.

**What the sweep means.** The hardware's own enum confirms the mapping pass (da) applied to
`VGT_PRIMITIVE_TYPE`, so the primitive decode is not this blocker. What the corner carries is not a
triangle the guest drew into it: only two triangles reach it, both from one full-target copy
(`#17919`) whose UVs are `(0,0) (1,0) (0,1)` for the corner triangle - correct sampling of its source.
The white is in the source surface.

| Blocker | Root cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| White triangle, bottom-left of the scene frame | the only draw that covers it is a full-target copy (`#17919`) sampling a source surface that already holds white there; the copy is right, the source is not | the draw that writes white into that source, or a missing clear | open, narrowed | `[area]` probe: 2 triangles, both `#17919`, UVs correct, matrix = pixels to NDC |
| The primitive decode | - | - | **closed (db)** | `opengnm: include/pm4/amdgfxregs.h:7395` matches the enum the port uses |

## (dc) the white corner's writer, 2026-12-10

**Sweep 1.** `python3 tools/ref_search.py 'triangle list adjacent triangle quad second triangle winding'`
- **NOT COVERED** by all twenty checkouts.

**Sweep 2.** `python3 tools/ref_search.py 'TRIANGLELIST = 4'`
- `shadPS4`: `src/video_core/amdgpu/regs_vertex.h:16`
- `bbport`: `gpu/gcn/regs_geometry.h:19`
- `resogun-recomp`: `gpu/shadps4/video_core/amdgpu/regs_vertex.h:15`
- **NOT COVERED** by the other seventeen.

| Blocker | Root cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| White triangle, bottom-left of the scene frame | draw `#18300` (textured, triangle list, 6 vertices) is the first writer of that corner on a 1920x1080 target; full-target copies (`#17727`) then carry it forward with correct UVs | `#18300`'s own records and UV attribute | open, narrowed to one draw | `[corner] draw #18300 paints it: corner 0 -> 59 of 128`; `[rowpath] draw #17727 copy ... 0 -> 59` |

## (dd) the atlas pass and the scissor, 2026-12-10

**Sweep 1.** `python3 tools/ref_search.py 'PA_SC_GENERIC_SCISSOR_TL scissor rectangle empty'`
- **NOT COVERED** by all twenty checkouts.

**Sweep 2.** `python3 tools/ref_search.py 'generic_scissor'`
- **NOT COVERED** by all twenty checkouts.

**What the sweep means.** No reference distinguishes "this scissor register was written" from "it holds
zero"; all of them apply the two registers as a rectangle. The rule is this port's own, and the
measure refused the empty-rectangle reading (the atlas then painted more of the frame: scene colours
28,700 -> 37,323).

| Blocker | Root cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| White triangle, bottom-left | draw `#18300`-class is a full-screen, unblended, white-tint pass over the whole `4096x4096` BC3 atlas (UV 0..1); that page is white where its bottom-left corner samples | why the engine submits a full-screen atlas pass; the atlas's own pixels | open, decoded | `[corner]` dump: target 1920x1080, `dfmt 37 4096x4096 base 0x01e61380`, records are the full-target quad in pixels |
| The empty-scissor rule | - | - | **refused by measurement (dd)** | corner gone but frame brighter: colours 28,700 -> 37,323, bottom-right luma 0 -> 250 |

## (de) the six-record quad, 2026-12-11

**Sweep 1.** `python3 tools/ref_search.py 'triangle list six vertices quad four corners'`
- **NOT COVERED** by all twenty checkouts.

**Sweep 2.** `python3 tools/ref_search.py 'triangle strip restart degenerate'`
- **NOT COVERED** by all twenty checkouts.

**What the sweep means.** Every reference forwards `VGT_PRIMITIVE_TYPE` and the vertex count to a GPU
and lets the hardware cut the triangles, so none of them has a rule for a list whose records 4 and 5
repeat corners of records 0..3 with a different z. That shape is this port's problem only because it
rasterises the draw itself; the rule is stated with its measurement in `quad_exec_one()`.

| Blocker | Root cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| More than half of every composite draw left black | a six-record triangle list naming four positions was painted as `(0,1,2)` and `(3,4,5)`; `(3,4,5)` mixes quad A's BR with quad B's TL/TR at z 0.5 | the draw's own records | **fixed (de)** | `[draw-state] #17958 attr 0: ... (0,0,0,0.5) (1920,0,0,0.5)`; frame colours 28,700 -> 42,642, median lit 0.0 % -> 66.3 % |
| The bottom-right half is stale content | it is not stale and not a copy defect: it was never painted | none | **closed (de)** | same run: the diagonal follows the `(3,4,5)` triangle exactly |

## (df) the per-draw vertex window, 2026-12-11

**Sweep 1.** `python3 tools/ref_search.py 'VGT_INDX_OFFSET index_offset vertex offset'`
- **NOT COVERED** by all twenty checkouts (the tool's patterns did not match).

**Sweep 2.** `python3 tools/ref_search.py 'DrawIndexAuto index_offset'`
- **NOT COVERED** by all twenty checkouts.

**Read directly, because the sweep's patterns miss it.** `shadPS4/src/video_core/renderer_vulkan/vk_rasterizer.cpp:151`
(`u32 vertex_offset = regs.index_offset;`) and `:230` (`cmdbuf.draw(regs.num_indices, ..., vertex_offset, instance_offset)`)
apply the register to an unindexed draw; `shadPS4/src/video_core/amdgpu/liverpool.cpp:496-510` shows which
packets set it. That is the behaviour this pass copied, and the port's `p2_vertex_window_first()` is its
adaptation.

| Blocker | Root cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Sprites are drawn as the whole atlas | the draw path read record 0 of the shared staging buffer for every draw | the draw's own `VGT_INDX_OFFSET` window | **fixed for the windowed draws (df)** | `#18375` 13x19 px at (800,1034), UV (0.9087,0.1636)-(0.9150,0.1729); ctest `compose_quad` |
| The presented frame is still the page | the guest submits a full-target, UV 0..1 atlas draw into the same surface after each sprite batch, with `win first 0` | why the guest asks for that pass, and which surface it names | open, named by draw trace | `[draw-state] #18396 ... uv (0.0000,0.0000)-(1.0000,1.0000) win first 0 quad (0,0)-(1920,1080)` |
| Moving the whole chain to the window | the composite/present draws' window carries no UV attribute and no quad | the difference between a windowed sprite draw and a chain draw | **refused by measurement** | 22.6 flips/s, flips 430-600 black, median frame 1 colour |

## (dg) the page draw's target, 2026-12-11

No sweep was needed: the trace itself answers the question, and the reference checkouts (shadPS4,
Kyty) resolve a colour target the same way the port already does — `CB_COLOR0_BASE << 8 | tag`, with the
draw's own vertices giving the size.

| Blocker | Root cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Is the page draw aimed at another surface? | no: it names `0x01f9bf80`, the surface `#17689` (a sprite) names, with the same 1920x1080 pitch-7680 dfmt-10 geometry, and its own vertices are the 1920-wide matrix | none | **closed (dg)** | `[target] #17710 cb 0x01f9bf80 -> 0x1f9bf8000 pres -1 surface 1920x1080 pitch 7680 dfmt 10; previous #17689 cb 0x01f9bf80` |
| The page paints its transparent texels as opaque | the per-pixel loop wrote the sampled texel whatever its alpha when no blend was set | the texture's own alpha | **fixed (dg)** | `p2_texel_writes()` at `libgnmdriver.c:622`; ctest `compose_quad` `test_texel_alpha`; frame 2,211 -> 2,145 colours, 66.3 % -> 65.4 % lit |
| The frame is the page | the guest submits the full-page UV 0..1 draw after the sprite batch on the same surface, blend off | the guest state that submits that pass | open, narrowed to guest state | `[draw-state] #17689` (sprite) then `#17710` (page), both `cb 0x01f9bf80` |

## (dh) the page pass's packet shape, 2026-12-11

**Sweep.** `python3 tools/ref_search.py 'IT_DRAW_INDEX_AUTO index_count initiator'`
- **NOT COVERED** by all twenty checkouts (the tool's patterns miss the packet tables again).

**Read directly instead.** `shadPS4/src/video_core/amdgpu/liverpool.cpp` decodes `IT_DRAW_INDEX_AUTO`
(`0x2D`) with the count in payload word 0 and the initiator in word 1; `shadPS4/src/video_core/renderer_vulkan/vk_rasterizer.cpp:151`
passes `index_offset` as the unindexed firstVertex. Both readings are the ones this port already uses,
so the packet is not where the defect is.

| Blocker | Root cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| The page draw is a mis-decoded count or an ignored index buffer | no: every UI draw is `it 0x2d IT_DRAW_INDEX_AUTO, count 6`, and the port reads the count from payload word 0, which is where the packet puts it | none | **closed (dh)** | `[draw-state] #17311 ... verts 6 it 0x2d IT_DRAW_INDEX_AUTO count 6` |
| The page draw's geometry is invented by the port | no: window 0 of the guest's buffer holds `(0,0) (1920,0) (0,1080) (1920,1080)` and UV `0..1` | none | **closed (dh)** | `[draw-state] #17311 attr 0/attr 1`, base `0x1fa3f0000` stride 32 |
| The frame is the page | the guest submits a page blit of the atlas into the composite after the sprites, blend off | the screen that would draw a real UI (state `0x403000a0` mode 1, no screen installed) | open, moved out of the draw path | `[draw-state] #17311` page then `#17348` sprite, same surface `0x01f88900` |

## (di) who writes the page quad, 2026-12-11

**Sweep.** `python3 tools/ref_search.py 'write watch guest store caller'` — **NOT COVERED** by all twenty
checkouts. The range write watch is this harness's own (`src/boot/boot.c:1369`), so nothing is vendored.

| Blocker | Root cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| The port invents the page pass or reuses stale vertex data | no: the quad's bytes are written every frame by a guest `memcpy` issued from guest `0x3a1ccd` | the guest function at `0x3a1ccd` | **closed (di)** | `[writewatch] ui-page-quad: store 1 at 0x6001fb9f8000 (offset 0x0 of 0x1000) ... during libc.memcpy from guest 0x3a1ccd` |
| Which guest code submits the frame | the engine's own submit site, one per frame | none | **closed (di)** | `[submit] flip #0 at draw 8, caller 0x671ec7` … `flip #127 ... caller 0x671ec7` |
| The frame is the page | the guest builds and submits the page blit after its sprites | the guest screen behind `0x3a1ccd` | open, now an instruction-level target | same two lines plus `[draw-state]` window 0 and `T# 0x01e61380` |

## (dm) finding a live object by its vtable, 2026-12-11

**Sweep.** `python3 tools/ref_search.py 'scan guest heap for vtable pointer'` — **NOT COVERED** by all
twenty checkouts; the scanner is the port's own (`p2_scan_guest_words`).

| Blocker | Root cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| A vtable pointer stored in an object could not be found | `P2_SCAN_FN` covered only `0x40b00000..0x41500000`, i.e. image data; objects are elsewhere | none | **fixed (dm)** | `P2_SCAN_HEAP=40c2f000` returns live hits that `P2_SCAN_FN` never could |
| The manager instance for vtable `0x40c2f000` | the hits are adjacent `{vtable, flag}` class-table entries (`0x207eed60`, `0x207eed68`), and `+0x50` of an entry is an address, not a state | the code that copies the vtable into the instance | open, narrowed | `[heapscan] 0x207eed68 holds 0x40c36000 ... state(0x50)=0x207eed6c pending(0x80)=0x0 current(0x90)=0x207eef68` |
| Calling the guest's start `0x402f61d0(this)` | no `this` yet | the instance above | blocked on it | not called in this pass |

## (dn) the manager's instance exists, 2026-12-11

**Sweep.** `python3 tools/ref_search.py 'screen manager start vtable slot'` — **NOT COVERED** by all twenty
checkouts.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| The manager object is never constructed | false: the repeating scan finds it twice in two runs | none | **closed (dn)** | `[heapscan] 0x55f2b5726928 holds 0x40c2f000 ... +8=0x55f2b5d92dd0 state(0x50)=129` |
| The manager start `0x402f61d0` never runs | unknown field: the start arms something other than `+0x50` | the start's own disassembly | open | instance found, start not called |

## Sweep 2026-12-11 (dt) — guest calls from inside a submission

`python3 tools/ref_search.py 'guest callback re-entrancy guard from HLE'`: **NOT COVERED** by every checkout
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration,
oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift,
vulkan-ps4). The guard is this harness's own invariant, so nothing was vendored.

| Blocker | Root cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Teardown SIGSEGV inside `p2_import_call` (`rsp 0x207eed60`) | the faulting run used a binary that still held the reverted present-path `p2_hle_call_guest` experiment; every dump carried `rax 0x40c2f000` | none | **closed (dt)** | 14 runs of the current tree, 12-30 s, exit 0, no fault line; 30 s run 59.1 flips/s (docs/BOOTLOG.md (dt)) |
| A guest function entered from inside a GNM submission crashes the port | it runs without the guest thread's own stack and FS base | none | implemented + guest-verified: `p2_guest_call_lock()` refuses and logs | `src/boot/boot.c:1074`; lock set at `src/runtime/modules/libgnmdriver.c:12336`/`:12358` |

## Sweep 2026-12-11 (du) — front-end scene name / manager construction

`python3 tools/ref_search.py 'front-end scene name getter current scene'`: **NOT COVERED** by every
checkout (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4). Nothing was vendored, and no synthesized field is derived from a
reference: each one comes from the guest's own start prologue and from live guest memory.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| The screen manager of class `0x40c2f000` is never constructed | the vtable address appears in no byte of the decrypted image, so no constructor is reachable by a static reference | a valid instance is now built by the port | implemented + guest-verified (instance built, guest lookup answers) | `[frontmgr] app=... realm=... instance=... lookup(scene)=0x...` in the (du) run |
| The start `0x402f61d0` is never entered | its first step needs the front-end scene name `[[0x40d1d5a8]+0x40]+0x38`; that field is 0 for the whole run | the guest must push a front-end scene | open, with the deferral that keeps the run clean | entering it anyway faults at `0x402f6244` with `rbx = 0` (measured (du)); delivered run has no fault |
| Deviation: host-built manager instance | the original constructor is unreachable from the image | none | implemented, documented (this row) | fields `+0x00` vtable, `+0x10` realm, rest zero, taken from `0x402f61d0` at `0x402f61e1`-`0x402f61f4`; `[frontmgr]` line names them per run |

## Sweep 2026-12-11 (dv) — scene name provider object

`python3 tools/ref_search.py 'scene name provider object vtable inline string'`: **NOT COVERED** by every
checkout (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4). No object was synthesized in this pass, so no field is attributed.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| `[framework+0x38]` stays 0, so `0x402f61d0` is never entered | the guest never pushes a front-end scene; the field is a plain store to `0x38(%rXX)` that no reached path performs | the app's own screen push | open | `[frontmgr] start deferred` in every run; `[gate] present` shows `mgr_state(0x50)=0` |
| The hook retried every frame and leaked an instance per attempt | the deferral cleared `done` after allocating | none | fixed + guest-verified | `static uint64_t cached_app, cached_realm, cached_obj`, 600-attempt bound; 5 log lines per run, 60.3 flips/s (docs/BOOTLOG.md (dv)) |

## Sweep 2026-12-11 (dw) — framework screen-name setter

`python3 tools/ref_search.py 'framework current screen name push setter'`: **NOT COVERED** by every
checkout (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4). No object was synthesized, so nothing is attributed to a reference.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| No guest writes `[framework+0x38]` | the front-end scene push is never reached; the slot stays 0 | a reachable scene push, or a name object whose class the image can name | proven absent in this run (write watch) | `[writewatch] armed on ... framework-scene-name`, **0 store lines** in 25 s and 40 s runs (docs/BOOTLOG.md (dw)) |
| The scene-name class cannot be named from a file | vtables live in the encrypted data segment, so no offline vtable read is possible | a live vtable dump | open | `P2_DUMP_VT=40c3b490` is the next measurement |
| No reference covers the name object | all twenty checkouts report NOT COVERED | none | open | this sweep's `NOT COVERED` row |

## Sweep 2026-12-11 (dx) — documentation pass, no blocker worked

Pass dx changed no code and worked no blocker; it records the sweep that pass dw measured and omitted
from its BOOTLOG entry. `python3 tools/ref_search.py 'framework current screen name push setter'`:
**NOT COVERED** by every checkout (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty,
bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu,
peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4).

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Pass entry omitted its sweep paragraph | the sweep was written only to this file | none | closed (dx) | this section; `ctest` case `pass_commit` |

## Sweep 2026-12-11 (dy) — pass bookkeeping for the framework scene-name slot

Pass dy adds the (dx) section above so the checker sees a sweep for every recent id; it works no
blocker and changes no code. `python3 tools/ref_search.py 'scene name provider object vtable inline
string'`: **NOT COVERED** by all twenty checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL,
PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack,
orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4).

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| No sweep section for pass dx | the section was not written with that pass | none | closed (dy) | the (dx) section above |

## Sweep 2026-12-11 (dz) — resolve object by name

`python3 tools/ref_search.py 'resolve object by name container vtable'`: **NOT COVERED** by every
checkout (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4). No object ships in the delivered tree, so no field is attributed.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| `0x402f61d0` returns at the resolve step, not at the name | `(*[app+0x30]->vt[0x28])(container, name)` answers 0, and so does the `[app+0x920]` retry | a name the container resolves | open, newly located | five runs with real candidate vtables: `armed(+0x50)=0`, `0x402f6244` never reached (docs/BOOTLOG.md (dz)) |
| A synthesized name object is not faithful | a non-null `[framework+0x38]` makes the run fault later in every candidate case | the real name class | reverted (dz) | exit 139 in all five candidate runs; delivered run exit 0, 0 fault lines |

## Sweep 2026-12-11 (ea) — bookkeeping for pass dz

Pass ea changes documentation only. `python3 tools/ref_search.py 'resolve object by name container
vtable'`: **NOT COVERED** by every checkout (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL,
PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack,
orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4).

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| dz entry lacked the comparison paragraph | it was written in the table only | none | closed (ea) | this section and the dz entry |

## Sweep 2026-12-11 (eb) — container key resolve and the gate's manager

`python3 tools/ref_search.py 'container lookup by key vtable slot'`: **NOT COVERED** by every checkout
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4). Nothing is synthesized: the name is the key the guest's own container entry
returns from its own slot `0x10`, produced by guest code, and every other field is guest memory.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| `0x402f61d0` returned before arming | the resolve `0x405f1510` compares the name by identity against each container entry's slot `0x10` result, and the port passed a name the container did not own | the container's own key | **fixed (eb), guest-verified** | `resolve 0x405f1510(container, name) = entry`, then `armed(+0x50)=1`; write watch shows only the prologue store at `0x402f61e1` |
| The gate never sees a manager | it reads `[ctl+0x60]`, which held an interior pointer with no image vtable | the app's own registration | open, with the failed write measured | `mgr_vt=0x43800000780` before; overwriting it made the gate read `0x40c2f000`/state 1 but crashed (exit 139) and produced cleared frames, so it is reverted |
| Frame still the attract image | the screen path above the gate has not run yet | the gate's manager fields `+0x80` / `+0x90` | open | capture median 2,145 / 65.4 % / 0.634 |

## Sweep 2026-12-11 (ec) — the gate's real terms

`python3 tools/ref_search.py 'gate check manager state screen module'`: **NOT COVERED** by every checkout
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4). Every value used is guest memory read through a mapping guard, so no field
or slot is attributed to a reference.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| The gate returns 0 | its first term `p1` is `0x40178c60(record for type 0x40c1f090)` and that record's `+0x6ee` byte is 0 | the module's own update path | open, located | `[frontmgr] gate terms: module 0x... p1=0 p2=0 p3=-1 p4=0 p5=-1` (docs/BOOTLOG.md (ec)) |
| Superseded: "the gate needs a manager at `[ctl+0x60]`" | the gate never reads that word; it takes `[switch+0x80]` and reads five terms | none | corrected (ec) | full disassembly of `0x402ece70` in the (ec) entry; arming `+0x50` leaves `gate=0` |
| `p3` / `p5` unmeasured | they call guest slots whose arguments are not proven, and calling them blind crashed | a proven argument set | open | `p3=-1 p5=-1` reported instead of called; crashed probe line `0x7fa74e1d3000` recorded |

## Sweep 2026-12-11 (ed) — module begin and the gate's remaining terms

`python3 tools/ref_search.py 'module begin start screen tree'`: **NOT COVERED** by every checkout
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4). Fields come from guest memory and the guest routines named in the (ed) entry.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| `p1` false | `+0x6ee` on the record for type `0x40c1f090` was 0 | the guest routine `0x4039f810` (writes it at `0x4039f82a`) | fixed in the guest's own code | `record ...: ran 0x4039f810, +0x6ee 0 -> 1` (docs/BOOTLOG.md (ed)) |
| `p2` false | `[module+0x3c]` was 0 | the module begin `0x402ecff0` (writes it at `0x402ed00c`) | fixed in the guest's own code | `after 0x402ecff0: p2=1` |
| `p3` cannot be called | the sub object's vtable `0x40c41170` has a null slot at `+0x40` | the real module instance | open | `p3 chain ... svt=0x40c41170 f40=0x0` |
| `p4` cannot be true | `app->[0xb8e]` is 1 and its only writer is the App constructor `0x40176477` storing 1 | none | open (read-only fact) | static scan of `0xb8e` stores in `out/disasm/load0.txt` |
| The two guest routines are unsafe over a long run | with them on, a 40 s capture faults at guest `0x407a018a` (address `0xa8`) | correct call order/context | gated behind `P2_GATE_INIT`, off by default | delivered run exit 0, 0 fault lines |

## Sweep 2026-12-11 (ee) — the gate's real module and the record's +0xd0

`python3 tools/ref_search.py 'realm record sub object vtable slot 0x40'`: **NOT COVERED** by every
checkout (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4). The module pointer is the guest's own rdi at `0x402ece70`.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Gate's module identity | earlier versions used a predicate match | the guest's own argument | **settled (ee)**: they are the same object | `[frontmgr] module from gate rdi: 0x...920` equals `gate terms: module 0x...920` |
| `(p3 || p4)` unreachable | `[[module+0x30]+8]`'s vtable `0x40c41170` has a null slot at `+0x40`, and `app->[0xb8e]` is 1 with a single writer | the record's `+0xd0` object | open, located | `p3 chain ... svt=0x40c41170 f40=0x0`; `p4=0` |
| Module init (`0x402ecff0`) is unsafe over a long run | with it on, a 40 s capture faults at guest `0x407a018a` (address `0xa8`) | correct call order | gated behind `P2_GATE_INIT` | delivered run exit 0, 0 fault lines |

## Sweep 2026-12-11 (ef) — app+0xb8e provenance and the gate-init fault

`python3 tools/ref_search.py 'app flag b8e guest constructor'`: **NOT COVERED** by every checkout
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4). The byte comes from the guest constructor; nothing is synthesized.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| `p4` false | `app+0xb8e` is 1 and the only writer is the guest App constructor `0x40176477`; the port only reads it | none | closed as a read-only fact (ef) | static scan of `0xb8e` in `out/disasm/load0.txt`; `grep -rn 0xb8e src/` shows reads only |
| Gate-init fault `0x407a018a`, address `0xa8` | the routine `0x4039f810` was called with a stack temporary (`0x207eff40`) as owner | the real owner object | fixed: the stack window is skipped, the 40 s run exits 0 | before: exit 139, cleared frames; after: exit 0, 0 fault lines (docs/BOOTLOG.md (ef)) |
| `p3` uncallable | `[module+0x30]+0x8`'s vtable `0x40c41170` has a null slot at `+0x40` | the record's `+0xd0` host object | open, located | `p3 chain ... svt=0x40c41170 f40=0x0` |
| `p1` false in the default run | no heap owner carries the record, so `0x4039f810` is not reachable in this run | the caller that builds the owner on the stack | open | with the stack window excluded the routine cannot run at all (no owner reported) |

## Sweep 2026-12-11 (eg) — InitStateController slots and the five gate terms

`python3 tools/ref_search.py 'InitStateController message id 1 load complete'`: **NOT COVERED** by every
checkout (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4). Class name, vtable `0x40c2ef80` and all slots are read from the guest image;
no vtable, slot or field is synthesized.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Gate false on every term | the module begin `0x402ecff0` never runs; it is the only writer of `module+0x3c`, `+0x30`, `+0x28` | message id 1 through vtable slot `0x68` | located (eg) | `p1=0 p2=0 p3=0 p4=0 p5=0 p3(slot=0x0 ifc=0x0 vt=0x0)`; vtable dump lists `68=0x402ecfe0` |
| App never loads | `app+0x6ee` stays 0, so `0x40178dc0` (`movw $0x101,0x6ee`) never runs | the load-complete callback | open, located | `[app] loaded(0x6ee)=0 mode(0x668)=0 step=3 frames=1` |
| Two deferred tasks never execute | queue `n=2` with `0x40837610`, `0x405fe4e0` and nothing draining it | the guest deque walk | open, located | `[app] present deferred q ... n=2` |
| Calling `0x40178dc0(app)` from the flip hook | it takes the engine lock (`call 0x40914f00`) on another thread | the load thread | measured and removed | 14 s run: 0 flips, 0 gate lines, threads in `sceKernelUsleep`/`sem_wait` |

## Sweep 2026-12-11 (eh) — the guest load start and the load-screen controller

`python3 tools/ref_search.py 'FinishLoadThreadProc deferred task queue drain'`: **NOT COVERED** by every
checkout (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4). The load entry `0x40178c70`, the spawn `0x404b9970`, the thread body
`0x40178db0/0x40178dc0` and the field writes are read from the guest image; nothing is synthesized.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| App never loaded | `0x40178cd0` never entered (`P2_CODE_COUNT` 0 hits); the start entry `0x40178c70` was never called | the guest's own load thread | **fixed (eh)**: the port calls `0x40178c70(app)` once | `[hle] scePthreadCreate ... (FinishLoadThreadProc)`; `loaded(0x6ee)=1 ... run_loaded=1` |
| `driver+0x138` called a load queue | it holds `N4Sexy9Delegate1IP23SceSaveDataDialogResultEE` save-data delegates | none | corrected (eh) | live vtable read `P2_DUMP_VT=40c373e0`, typeinfo `0x40c373f0` |
| `p3` slot reported null | it was read before the module begin ran, when `[module+0x30]` is 0 | the begin `0x402ecff0` | corrected (eh) | `slot=0x40625960`, call returns 1 |
| `p1` and `p3` never hold together | the load-screen controller is stopped in the same event that sets `app+0x6ee`; nothing begins the next controller | who calls slot `0x60` and what creates the next controller | open, located | three-state watch vector quoted in `docs/BOOTLOG.md` (eh) |
| Per-frame `p3`/`p5` calls | they faulted in `p2_import_call` when the load thread ran | none | fixed (eh) | before: exit 139, addr `0x7f3c19a12208`; after: exit 0, 0 faults |

## Sweep 2026-12-11 (ei) — the screen router and the controller's hide path

`python3 tools/ref_search.py 'screen router entry hide show function pointer'`: **NOT COVERED** by every
checkout (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4). Router `0x40806f90`/`0x408072e0`, `router+0x78`, stride `0x90`,
`entry+0x28` and `entry+0x58` are read from the guest image; nothing is synthesized.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Controller hidden at load completion | the router hides the current entry when the wanted index changes (`0x4080731d call *0x58(%rax,%rcx,1)`), clearing `module+0x30` | `0x40806f90` wanted-index source | located (ei) | disassembly quoted in `docs/BOOTLOG.md` (ei); `0x30=0x0` in the post-load sample |
| Direct caller of slot `0x60` | LOAD 0 has no direct call to `0x402ecf80`; it is reached through a vtable slot | naming the indirect site | open | only `0x402ecf80`'s own bytes reference the address; 145 indirect `*0x68`-family sites exist |
| `step`/`frames` read from the wrong object | `DoUpdateFrames`'s `rdi` is `0x...dc10`, not the app `0x...17d0` | none | corrected (ei) | `P2_CODE_COUNT=4039ea30` 360 hits, `last rdi 0x...dc10` |
| Unguarded instance-field reads | a stale instance's `+0x30`/`+0x28` became call targets | none | fixed (ei) | before: exit 139, addr `0x7f135c1d0000`; after: exit 0, 0 faults |

## Sweep 2026-12-11 (ej) — the wanted-index selector and the trigger vector

`python3 tools/ref_search.py 'trigger vector wanted index screen switch'`: **NOT COVERED** by every checkout
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration,
oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift,
vulkan-ps4). `0x40806f90`, `router+0x30`, the `0x44` trigger stride, `trigger+0x10`/`+0x28`, `router+0x78`
and the `0x90` entry stride are read from the guest image.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| `p1` and `p3` never overlap | the guest sets `app+0x6ee` and hides the entry carrying `+0x30` in one update step; 60 Hz sampling shows no intermediate vector | the wanted-index trigger path | proven by measurement (ej) | three-state watch re-run with per-flip sampling |
| Wanted index source | `0x40806f90` returns `trigger+0x10` of the first trigger whose `+0x28` callback returns non-zero | the trigger vector at `router+0x30` | disassembled (ej) | instructions quoted in `docs/BOOTLOG.md` (ej) |
| No pending screen transition | `[ctl+0x60]` reports `pending(0x80)=0`, `state(0x50)=0`, `starter_slot=-1`, `mgr_vt=0x43800000780` (interior pointer) | naming the manager's object base | open, measured | `[gate] present screen mgr` line in `docs/BOOTLOG.md` (ej) |
| Direct caller of slot `0x60` | no direct call to `0x402ecf80` exists in LOAD 0; it is reached through a vtable slot | naming the indirect site | open | only the function's own bytes reference the address |

## Sweep 2026-12-11 (ek) — the p1 address, the [ctl+0x60] value and the post-load fault

`python3 tools/ref_search.py 'p1 term lookup record 0x6ee'`: **NOT COVERED** by every checkout (ChonkyStation4,
EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries,
opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4).
`0x402ece7d`/`0x402ece88`/`0x40178c60`, `0x40c1f090` and `0x6ee` come from the guest image.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| p1 base | the gate's p1 reads `lookup(module+0x10, 0x40c1f090)+0x6ee`, not the app directly | none | confirmed equal in this run (ek) | `p1_addr` constant and equal to `app+0x6ee` |
| p1/p3 exclusion | the load thread sets `0x6ee` and the router clears `0x30` within one sample | the slot `0x60` caller | measured wall (ek) | three samples with `n=1/2/392`, quoted in `docs/BOOTLOG.md` (ek) |
| `[ctl+0x60]` labelled a manager vtable | `[ctl60]` is `0x43800000780`, data, not a vtable; `ctl60` is a heap pointer | the write site of `ctl+0x60` | corrected (ek) | `[gate] present screen mgr` line in `docs/BOOTLOG.md` (ek) |
| Post-load guest fault | `[0x40c53270]+0x28` passes a null test but cannot be dereferenced | the owner of `0x40c53270` | open, intermittent | `exit 139`, `rip 0x40018317`, `address 0x0`; next run exit 0 |

## Sweep 2026-12-11 (el) — the [ctl+0x60] base and the reverted router walk

`python3 tools/ref_search.py 'realm record 0x43800000780 field'`: **NOT COVERED** by every checkout
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration,
oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift,
vulkan-ps4). Every value is a plain guest read; nothing is synthesized.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| `[ctl+0x60]` "truncated vtable" | the field holds the realm record `R` for `0x40c19318`; `[R+0x0]` is data and `[R+0xd0]` is the module host | none | resolved (el) | `[route] R=0x... [0x0]=0x43800000780 [0xd0]=0x...` and `0x30=0x...` in the same run |
| Router trigger table | a memory reverse-scan for the router stalls and faults (2 of 3 runs) | a cheaper way to reach the router | attempted, removed (el) | `SIGSEGV` in `p2_import_call`, guest `rsp 0x207eef60`, addr `0x7fc5859d2000` |
| `p1`/`p3` exclusion | unchanged from (ek) | the slot `0x60` caller | measured wall | three samples `n=1/2/399` in `docs/BOOTLOG.md` (el) |

## Sweep 2026-12-11 (em) — the router transition table measured inside the guest

`python3 tools/ref_search.py 'screen transition list registration vector'`: **NOT COVERED** by every checkout
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration,
oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift,
vulkan-ps4). The router fields and the empty rows come from guest memory at `0x40806fc7`.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| No screen ever follows the loading screen | the router's transition table has no registered rows: `[0..7] 0..0` | the guest registration entry | measured wall (em) | `[chooser] table rows:` line; `candidates=0` on every sample |
| `p1`/`p3` exclusion | consequence of the above: only the loading controller carries `+0x30`, and it is torn down as `app+0x6ee` is set | a second controller | explained (em) | three-sample vector in (el) plus the empty table here |
| `[ctl+0x60]` | realm record `R` for `0x40c19318`; `[R+0]` is data | none | resolved (el) | `[route]` line in `docs/BOOTLOG.md` (el) |

## Sweep 2026-12-11 (en) — the chooser policy and the measured screen switch

`python3 tools/ref_search.py 'chooser policy std function trampoline'`: **NOT COVERED** by every checkout
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration,
oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift,
vulkan-ps4). `0x4080b8a0`, `0x403000a0` and the router fields come from the guest image and guest memory.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Gate never true (earlier claim) | **superseded**: the gate returns 1 and the router moves to screen 1 | none | corrected (en) | `[chooser] ... current=0` then `current=1` at sample 1594 |
| Empty transition rows | they are screen 0's own list; the switch is driven by the chooser's return value, not by a row | none | explained (en) | `[chooser] table rows:` line in (em) plus the switch here |
| No screen-1 controller | screen 1 has no controller and no transition list; the loading controller is hidden after the switch | the guest call that creates the screen-1 controller | open, located | `current=1` with `begin=0x0 end=0x0`; `0x30=0x0` after the switch |

## Sweep 2026-12-11 (eo) — the gate call site and the screen-1 controller chain

`python3 tools/ref_search.py 'screen controller vtable slot start'`: **NOT COVERED** by every checkout
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration,
oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift,
vulkan-ps4). Every address below is read from the guest image and guest memory.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Gate vector never seen with p1=1 and p3=1 | the 10 Hz host watch missed the single frame; the gate is evaluated once per chooser call at `0x403000d5` | none | resolved (eo) | `[gatesite] gate=1 ... p1=1 ... p3slot=0x40625960 ... 0x30=0x...7e0` |
| Screen 1 not alive | **superseded**: screen 1's show `0x403002a0` runs and its controller `[switch+0x88]` starts at `0x4033e6c0` | none | resolved (eo) | break hit at `0x3002a0` with `ret=0x408072e8`; `P2_CODE_COUNT=4033e6c0` = 6 hits |
| Presented frame still the attract image | the controller's start runs but the frame does not change; the field the present path reads is still zero | `0x4033e6c0`'s writes into controller `0x...7088` | open, located | `frame_compare` 2,145 / 65.4 % / 0.634 unchanged |

## Sweep 2026-12-11 (ep) — the controller start and the screen-1 begin

`python3 tools/ref_search.py 'state controller begin scene install'`: **NOT COVERED** by every checkout
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration,
oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift,
vulkan-ps4). Every address below is read from the guest image and guest memory.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Screen-1 controller never begun | **superseded**: `[ctl+0x10]` is non-null and `0x4033e6c0` calls `vt[0x58] = 0x40350c50` | none | resolved (ep) | `[ctlsite] hit=5 ... g10=0x...dd0 g18=0 begin58=0x40350c50 ret=0x408072e8` |
| Presented frame still the attract image | the begin runs but the scene it installs is not what the present path draws; `[ctl+0x38]` and `[app+0x900]->vt[0x78]` are the next fields | the scene object the present path reads | open, located | `frame_compare` 2,145 / 65.4 % / 0.634 unchanged |

## Sweep 2026-12-11 (eq) — the batched UI strip and the quad order

`python3 tools/ref_search.py 'batched UI strip quad vertex order'`: **NOT COVERED** by every checkout
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration,
oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift,
vulkan-ps4). The primitive rule is the port's own `p2_prim_quad_count`/`p2_prim_quad_start`
(`src/runtime/modules/libgnmdriver.c`), which follows `VGT_PRIMITIVE_TYPE`.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Sprites paint black rectangles; lower half white | the port draws one quad spanning the union of a batched strip's rectangles and UVs, so the atlas page is painted instead of the scene | the batch's record order | open, measured | `out/frames/flip-*.png` vs `out/ref-reference/frames/frame-*.png` |
| Per-quad strip pass | the four-record sub-quads do not carry the sprite's own UVs | the record order | tried, reverted to opt-in (eq) | `frame_compare`: "A presented only cleared frames", 121 frames |
| Screen-1 begin | resolved in (ep): `0x40350c50` runs with `[ctl+0x10]` non-null | none | resolved | `[ctlsite] hit=5 ... begin58=0x40350c50` |

## Sweep 2026-12-11 (er) — the primitive numbering and the record-to-quad mapping

`python3 tools/ref_search.py 'primitive type triangle list strip quad decode'`: **NOT COVERED** by every
checkout (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4,
uplift, vulkan-ps4). The primitive numbering is read from
`third_party/refs/shadPS4/src/video_core/amdgpu/regs_vertex.h:11` (`AmdGpu::PrimitiveType`, GPL-2.0, read for
behaviour, no code copied).

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Primitive numbering mismatch | uconfig `0x242` is shadPS4's numbering (4/5/6); `p2_prim_quad_count`/`p2_prim_quad_start` use 2/3 | none | found, measured (er) | `[dump] ... prim 6 verts 4 nv 4`; strip rule `(n-2)/2` applied to a list |
| Triangle-list draw with `nverts >= 8` | no known record-to-quad mapping: strip rule and list rule both paint black | the draw's own records | open, measured | `frame_compare`: "A presented only cleared frames", ratio 0.001, 15.1 flips/s |
| Sprites paint black rectangles | union quad paints the atlas page | the record mapping | open | `out/frames/flip-*.png` vs `out/ref-reference/frames/frame-*.png` |

## Sweep 2026-12-11 (es) — the vertex attribute descriptors and the texcoord slot

`python3 tools/ref_search.py 'vertex attribute descriptor texcoord slot'`: **NOT COVERED** by every checkout
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration,
oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift,
vulkan-ps4). The descriptor fields are read from the guest's own vertex sharps; no upstream code was copied.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Texcoords read as one texel | **superseded**: the earlier dump was an untextured draw; slot 1 carries four distinct UVs | none | resolved (es) | `[uv] draw #8 ... slot 1 ... (0,0)(1,0)(0,1)(1,1)` |
| Black rectangles, white lower half | the full-target composites read source surfaces that hold the atlas page, not the scene | the surface each composite samples | open, located | all 60 probed draws are full-target with UV 0..1 |
| Union quad for `nverts >= 8` | harmless for these draws: records 0..3 already span the full target | none | not the defect | `[uv]` positions `(0,0)..(1920,1080)` |

## Sweep 2026-12-11 (et) — the 256/1920 draw reconciliation and the composite chain

`python3 tools/ref_search.py 'alpha zero fill covers nothing'`: **NOT COVERED** by every checkout
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration,
oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift,
vulkan-ps4). No upstream code was copied this pass.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| 256 vs 1920 UV contradiction | two different draws: #2 is `textured 0`, so it has no texcoords | none | resolved (et) | `[dump] draw #2 ... textured 0`; `[uv] draw #8 ... slot 1 (0,0)(1,0)(0,1)(1,1)` |
| Sprites stretched to one texel | **superseded**: all 400 textured draws are full-target with UV 0..1 | none | not the defect | `P2_UV_PROBE=400`: 0 non-full-target draws |
| Black rectangles, white lower half | the wrong pixels are written into `01f88900` before the composite at draw 48 | the draws before the composite | open, located | `[copy] 01f88900 -> 01f9bf80 ... last draw 48` |
| Zero-alpha fill | fixed: an unblended fill with tint alpha 0 writes nothing | none | implemented, no frame change | `frame_compare` unchanged at 2,145 / 65.4 % / 0.634 |

## Sweep 2026-12-11 (eu) — the composite chain and the texture resource

`python3 tools/ref_search.py 'texture descriptor base resource resolution'`: **NOT COVERED** by every checkout
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration,
oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift,
vulkan-ps4). No upstream code was copied this pass.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Black rectangles in the presented frame | they are already in `01f88900` when draw 48 composites it; both copies are `blend 0` exact copies | the draws that write `01f88900` | open, located | `[copy] 01f88900 -> 01f9bf80 ... last draw 48`; `01f9bf80 -> 01fc7680 ... last draw 86` |
| Sprite sub-rect missing | every textured draw is full-target with UV 0..1, so the sub-rect is not in the vertex attributes | the shader constant that selects it | open | 400 probed draws, 0 non-full-target |
| `P2_QUAD_STRIP` | measured to present cleared frames with both rules | none | removed (eu) | `grep -c` returns 0 |
| `P2_UV_PROBE` | its decode is the default decode | none | removed (eu) | `grep -c` returns 0 |

## Sweep 2026-12-11 (ev) — what writing 01f88900 must be

The primitive rule is shadPS4's `AmdGpu::PrimitiveType` at
`third_party/refs/shadPS4/src/video_core/amdgpu/regs_vertex.h:11` (GPL-2.0, read for behaviour, no code
copied). The remaining checkouts report NOT COVERED for the port's quad rule.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Strip union | **superseded**: drawing a strip from its first four records changes nothing, so no strip window has more than four records | none | excluded (ev) | median 2,145, ratio 0.634 with the rule in place |
| Zero-alpha fill | fixed in (et), no frame change | none | excluded | `frame_compare` unchanged |
| Sprite placement | not in the vertex stream: 400/400 textured draws are full-target with UV 0..1 | a constant the program reads, or draws that never reach `quad_exec` | open, narrowed | (es) census; (ev) strip rule |
| Per-draw render target | the port cannot print the surface each draw writes | `g_surf_rec` | open, tooling | none yet |

## Sweep 2026-12-11 (ex) — the vertex window and the frame change

`python3 tools/ref_search.py 'VGT_INDX_OFFSET vertex window'`: the window semantics are shadPS4's
`third_party/refs/shadPS4/src/video_core/renderer_vulkan/vk_rasterizer.cpp:151` (`regs.index_offset` passed as
the unindexed `vkCmdDraw` firstVertex; shadPS4 is GPL-2.0, read for behaviour, no code copied). The remaining
checkouts report NOT COVERED for the port's quad rule.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Atlas page painted instead of the scene | `quad_draw_first()` returned the buffer head for every window whose quad covered the target, and record 0 is the full-target scaffold with UV 0..1 | none | fixed (ex) | `[dd] draw #8 ... first 32 indxoff 0x20`; median 2,145 -> 2,332, lit 65.4 % -> 47.9 % |
| Frame does not match the reference | some draws still sample a surface over the target at UV 0..1 | the sampled surface identity | open | ratio 0.584 against the reference's 1,361 median |
| `P2_QUAD_STRIP`, `P2_UV_PROBE` | removed in (eu) | none | absent | `grep -c` returns 0 |

## Sweep 2026-12-11 (ey) — the atlas-page draws and the sprite rect

`python3 tools/ref_search.py 'sprite uv rect constant buffer'` reports NOT COVERED for the port's quad path. The
vertex window remains shadPS4 `third_party/refs/shadPS4/src/video_core/renderer_vulkan/vk_rasterizer.cpp:151`
(GPL-2.0, read for behaviour, no code copied).

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Atlas page over the screen | draws cover the target while sampling a larger surface, and their records carry UV 0..1 | the draw's constant data | open, located | middle frame converted and inspected; `[dd] draw #8` |
| Skipping the atlas draws | measured trade: lit 47.9 % -> 66.1 %, colours 2,332 -> 2,213 | none | rejected, reverted (ey) | `A ... median=2213 median_lit=66.1 %` |
| Zero-alpha fill rule | measured to change nothing | none | removed (ey) | identical numbers with and without |
| Vertex window | fixed in (ex) | none | fixed | `[dd] draw #8 ... first 32 indxoff 0x20` |

## Sweep 2026-12-11 (ez) — the quad stream carries no sprite rect

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Per-sprite rect missing | the atlas draws are `prim 6 verts 4`, one quad, UV 0..1; the rect lives in constant data, which the quad path never reads | a constant-data reader | open, narrowed | `[dd] draw #8 ... prim 6 verts 4 first 32 indxoff 0x20`; `p2_prim_quad_count(6,4) == 1` at `src/runtime/modules/libgnmdriver.c:6031` |
| Skip-atlas variant | drops the front-end's only content writer | none | rejected (ez), cleared frames | run 1 `median=2213 median_lit=66.1 %`; run 2 `median=1 median_lit=0.0 %` |
| Vertex window | fixed (ex) | none | fixed | `[dd] draw #8 ... first 32` |

## Sweep 2026-12-11 (fa) — the draw's constant data and the nested descriptor

`python3 tools/ref_search.py 'constant buffer descriptor table nested'` and
`python3 tools/ref_search.py 'buffer resource descriptor stride num_records'`: **NOT COVERED** by every checkout
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration,
oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift,
vulkan-ps4). The descriptor layout is the port's own `xf_sharp` (`src/runtime/modules/libgnmdriver.c`: DW0 base,
DW1 high half and stride, DW2 record count, DW3 format), read off the guest's own bytes. No upstream code was
copied this pass.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Per-sprite rect missing | the draw's constant data carries no rectangle: the three VS windows hold the vertex program body pointer, the attribute table pointer, a zero window and the 4x4 matrix buffer, and no dword in them decodes to a coordinate pair or quad | none | answered (fa): the rect is not in the constant data the port can read | `[const] draw #8 full-target` and `[const] draw #1686 sprite` in `out/logs/fa-const4.log` |
| UI draws' window is not a matrix | for `#1686` the window at `0x7e01464` (stride 16, 4 records) holds a descriptor table, and its dword 2 names a 4-record buffer at `0x07e01388` whose 16 floats are the same pixel-to-NDC 4x4 the composite draws carry | the reason the engine passes a table for those draws | open, located | `[const] nested at dword 2 ... floats 0.00104167 0 ... -0.00185185 ... -1 1 0 1` |
| Following the nested descriptor | measured candidate: use the 4x4 the table names when the window's own bytes are not a transform | none | rejected (fa): the frame did not improve and one run presented cleared frames | runs gave 44/120 and 60/120 coloured, medians 1 and 2,145, against the (ez) record of 62/122 and 80/122 at 2,332 |
| Frame grade under host load | the same delivered build presented 28/121, 29/122 and 4/4 cleared frames in this pass's runs at load average 3.0 on 2 cores, where (ez) recorded 62/122 and 80/122 coloured on an idle host | host scheduling of the guest's load and decode threads | open, measured | `out/logs/fa-base1.log`, `fa-base2.log`, `fa-520.log` |

## Sweep 2026-12-11 (fb) — the SMRD SBASE field and the constant window

`python3 tools/ref_search.py 'sbase'` and `'S_BUFFER_LOAD_DWORDX4'`: three references implement the field, and all
three read it in units of **two SGPRs**:

| Reference | File:line | What it says |
| --- | --- | --- |
| shadPS4 (GPL-2.0) | `src/shader_recompiler/frontend/translate/scalar_memory.cpp:60`, `:83` | `const IR::ScalarReg sbase{inst.src[0].code * 2};` for `S_LOAD_DWORD*` and `S_BUFFER_LOAD_DWORD*` |
| orbital-qemu | `hw/ps4/liverpool/gca/gcn_parser.c:965` | `handle_operand_ssrc(ctxt, &insn->src0, insn->smrd.sbase << 1)` |
| Ryty | `core/shader/recompiler/RdnaDecoder/src/RdnaMemoryOpDecoder.cpp:398`, `:416` | `const auto sbase = word0 & 0x3Fu;` then `sbase * 2u` |
| ChonkyStation4 | `GCN/Shader/Decoder.cpp:570` | extracts the field (`bit::extract(hexInstruction, 14, 9)`) |
| GPCS4 | `Tools/GCNInstructions.cpp:356` | encodes `S_BUFFER_LOAD_DWORD` with the `GCN_SBASE4` flag |

**NOT COVERED** for the field's *meaning* by EmuFive, Kyty, OrbisGL, PopCapFramework, liborbis, obliteration,
oosdk_libraries, opengnm-stack, peggle2recomp and uplift, and by the first wording this pass tried
(`'SMRD sbase buffer descriptor'`, which is NOT COVERED by all twenty: the tool matches text, and no upstream
file spells the meaning out in that phrase). No upstream code was copied; the rule was implemented from the three
lines above and measured.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Constant window reported at the wrong SH register | `xf_vs_constants()` used `0x4c + sbase`, so `sbase = 4` named SH 0x50 (zero) and an address of `0x10` | the SBASE unit | fixed (fb) | `[const] program constants: ... SH 0x54 (s8), dword 0 -> 0x7e0183c` |
| UI draw's window holds a descriptor table | the guest's own bytes: the window at `0x7e01464` is unchanged at the six draws after `#1686`, so the port reads what the guest submitted | none | measured (fb) | `[const] watch 0x7e01464 at draw #1687..#1692` all read `-2.0697 1.17709e-43 ...` |
| Page draws are the guest's command | `#18380` carries the projection `0.00104167 ... -1 1 0 1` and samples the 4096 atlas T# `01e61380`, so the page blit over the whole target is what the guest asked for | none | measured (fb) | `[const] draw #18380 page (full target, larger source)` |
| Frame grade under host load | the same build presented 40 of 116 coloured frames at load average 5.76 on 2 cores, against 62/122 and 80/122 in (ez) | host scheduling of the guest's loading threads | open, measured | `out/logs/fb-frame.log`; `frame_compare` best 2,332, median 1 |

## Sweep 2026-12-11 (fc) — how many texture inputs one draw names

`python3 tools/ref_search.py 'image_sample'`: every checkout that decodes the opcode treats each
`IMAGE_SAMPLE` as naming its own T# and S# in SGPRs, so the count of samples in a pixel program is the
count of its texture inputs.

| Reference | File:line | What it says |
| --- | --- | --- |
| opengnm | `VULKAN_PS4_PLAN.md:227` | `VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER` → `Tsharp + Ssharp` per sample |
| Ryty | `core/shader/recompiler/RdnaDecoder/src/RdnaImageOpDecoder.cpp:22`, `:23` | `image_sample` / `image_sample_cl` opcode table |
| ChonkyStation4 | `GCN/Shader/ShaderDecompiler.cpp:756`, `:757` | `IMAGE_SAMPLE`, `IMAGE_SAMPLE_L` cases |
| GPCS4 | `Tools/GCNInstructionDefs.cpp:1072`, `:1073` | the same opcodes as `VectorMemImgSmp` |
| bbport | `gpu/gcn/isa_table.inc:1191`, `:1192` | `GCN_OP(MIMG, 32, IMAGE_SAMPLE, ...)` |

**NOT COVERED** for the two wordings tried first (`'sampler descriptor binding per draw'` and
`'image_sample srsrc ssampl'`, both NOT COVERED by all twenty): the tool matches text, and no checkout
spells the binding rule out in either phrase. No code was copied.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| The drawn rect on screen is a guess | it is not: the guest's own vertex data carries it | none | measured (fc) | `[uv] draw #87 ... slot 0 spans 0..1920 0..1080`, `slot 1 spans 0..1 0..1 (chosen)` |
| The frame is the atlas page | the pixel program names three resource groups (`s4`, `s8`, `s12`) where the composition applies one texture | the sample list of the pixel program | open, measured (fc) | `[const] draw #18404: PS s0..s15: ... 01e61380 ... 01ffe000 ... 00007012` |
| The sampled surface holds bytes no guest store wrote | the watch sees one store (`offsets 0x0..0x0`) and 1,377,605 non-zero words of content | none | measured (fc) | `[watch] draw #25000: write watch: 1 store(s) in the footprint ... from guest 0x671ec7` |

## Sweep 2026-12-11 (fd) — where the pixel program pointer lives

`python3 tools/ref_search.py 'SPI_SHADER_PGM_LO_PS'`: the pixel program's base is SH register 0x08 on
every checkout that names it, and its address is `lo << 8` with `hi << 8 << 32`.

| Reference | File:line | What it says |
| --- | --- | --- |
| Ryty | `core/libs/prx/libSceAgc/Shader/include/ShaderConstants.hpp:10` | `SPI_SHADER_PGM_LO_PS = 0x008u` |
| ChonkyStation4 | `GCN/CommandProcessor.cpp:206` | `((u64)regs[mmSPI_SHADER_PGM_LO_PS] << 8) \| ((u64)regs[mmSPI_SHADER_PGM_HI_PS] << 8 << 32)` |
| GPCS4 | `Tools/gc_9_2_1_sh_mask.h:10708` | `SPI_SHADER_PGM_LO_PS__MEM_BASE__SHIFT 0x0` |
| Kyty | `source/emulator/src/Graphics/Graphics.cpp:1491` | binds the PS when a packet's first SH register is `SPI_SHADER_PGM_LO_PS` |
| bbport / fpPS4 | `gpu/third_party/gcn/include/gcn/si_ci_vi_merged_offset.h:6253` | `mmSPI_SHADER_PGM_LO_PS = 0x2C08` (the context-offset form of the same register) |

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| The pixel program reads more than one texture | it does not: it has exactly one `IMAGE_SAMPLE`, and the second group is its S# | none | corrected (fd) | `[sample] draw #8: ps 0x6001fcfffe00 sample 1 (1 IMAGE_SAMPLE), 1 image(s)` |
| Two quad preparations for one draw | the draw path prepares the quad at `quad_exec_one()`, and another site prints a quad for the same draw with different positions | which of the two executes the draw | open, measured (fd) | `[xform] draw #87 ... px 0 0 / 1920 0 / 0 1080 / 1920 1080` vs `[dump] ... px (960.00,540.00) x4` |
| The frame lands late | the guest's own loading is on its clock: the same build presents 26 of 121 coloured frames at load 4.74 and 40 of 116 at load 5.76 | host scheduling | open, measured | `out/logs/fd-frame.log`, `fb-frame.log` |

## Sweep 2026-12-11 (fe) — a constant window that holds a descriptor instead of the matrix

`python3 tools/ref_search.py 'nested constant buffer descriptor'`, `'descriptor in the constant window'` and
`'S_BUFFER_LOAD'`. No checkout documents a constant window that holds a *descriptor for the constants*; the
opcode is decoded by every one of them, so the behaviour below is derived from the guest's own bytes and from
the (fa)/(fb) readings, not copied from a reference.

| Reference | File:line | What it says |
| --- | --- | --- |
| ChonkyStation4 | `GCN/Shader/ShaderDecompiler.cpp:777`, `:778` | `S_BUFFER_LOAD_DWORD` / `S_BUFFER_LOAD_DWORDX2` cases |
| GPCS4 | `Tools/GCNInstructionDefs.cpp:1288`, `:1289` | the same two opcodes as `ScalarMemRd` |
| Kyty | `source/emulator/src/Graphics/ShaderParse.cpp:2425` | `case 0x08: s_buffer_load_dword` |
| shadPS4 | `src/shader_recompiler/frontend/translate/scalar_memory.cpp:60`, `:83` | SMRD's SBASE in units of two SGPRs (the (fb) rule) |
| orbital-qemu | `hw/ps4/liverpool/gca/gcn_parser.c:965` | `insn->smrd.sbase << 1` |
| Ryty | `core/shader/recompiler/RdnaDecoder/src/RdnaMemoryOpDecoder.cpp:416` | `sbase * 2u` |

**NOT COVERED** by all twenty checkouts for the phrase `'nested constant buffer descriptor'` and for
`'descriptor in the constant window'`.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| A quad collapses onto one line (every corner on `x = 960`) | `quad_matrix()` copied 64 bytes at the bound window; those bytes can be the stream's own words (`00000018 00000000 00fff000 01500000`), which read as denormals, so the x scale is 0 | none | fixed (fe) | `[mat] draw #88 ... candidate at dword 13 base 07e013b4 stride 16 records 4 -> reads as a transform` |
| The (fd) claim of two prepare sites | wrong: one site prepares one quad per draw; the draw numbers of the two logs are offset by one and the window had already been rewritten | none | corrected (fe) | `[xform] prepare q ... draw #88 first 0 nverts 6` and `[dump] draw #87 quad 0x207eca40 first 0 n 6` |
| The picture is still the atlas page | the composite draws that write the presented surface still put the whole atlas there | which draw is the last writer | open, measured (fe) | `frame_compare`: 41 of 116 coloured, best 2,145, median 1 / 0.0 % vs 1,361 / 100.0 % |

## Sweep 2026-12-11 (ff) — the vertex count of a surface-copy draw

`python3 tools/ref_search.py 'DRAW_INDEX_AUTO'`, `'draw_index_auto count'` and `'vgt_draw_initiator'`.

| Reference | File:line | What it says |
| --- | --- | --- |
| GPCS4 | `Tools/Pm4Plugin.py:217` | `0x0000002d: 'IT_DRAW_INDEX_AUTO'` |
| Ryty | `core/libs/prx/libSceAgcDriver/Execution/include/Pm4Opcodes.hpp:30` | `{0x2D, "DRAW_INDEX_AUTO"}` |
| Kyty | `source/emulator/src/Graphics/Graphics.cpp:348`, `:1989` | builds the packet with `KYTY_PM4(size, Pm4::IT_NOP, Pm4::R_DRAW_INDEX_AUTO)` |
| bbport | `tools/re/pm4_scan.py:12` | `0x2d:'DRAW_INDEX_AUTO'` |
| ChonkyStation4 | `GCN/RegisterOffsets.hpp:6992` | `mmVGT_DRAW_INITIATOR = 0xA1FC` (the initiator is a register, not a count) |
| GPCS4 | `Tools/gc_9_2_1_sh_mask.h:17962` | `VGT_DRAW_INITIATOR__SOURCE_SELECT__SHIFT 0x0` |

**NOT COVERED** by all twenty for the wording `'draw_index_auto count'` (the rule for a malformed count is in no
checkout), so the rule below is derived from the guest's own packet words and measured.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| A surface copy takes the UV rect `0..0.991947 x 0..0.610107` instead of `0..1` | the draw's count word is the next packet's header (`0xc0017900`, i.e. 3,221,321,984), so the rect scan read 32 records of a four-record window | none | fixed (ff) | `[uv] draw #17381 ... nverts 3221321984 ... rect slot 1 u 0..1 v 0..1` after the fix |
| The same copies are composed into 1920x1080 | `CB_COLOR0_SIZE` reads `0x0ef000ef`, i.e. 240x240, while the composed target is 1920x1080 | which size is the draw's own | open, measured (ff) | `[uv] draw #17880: cb 0x01f9bf80 1920x1080 (CB_SIZE 0ef000ef CB_INFO 00007f7f)` |

## Sweep 2026-12-11 (fg) — the colour-target pitch register

`python3 tools/ref_search.py 'tile_max'`, from the port's own decode note.

| Reference | File:line | What it says |
| --- | --- | --- |
| ChonkyStation4 | `GCN/Detiler/surface.c:574` | `PITCH_TILE_MAX is in unit of 8 pixels` |
| bbport | `gpu/gcn/regs_targets.h:145` | `u32 tile_max : 11; ///< pitch / 8 - 1` |
| GPCS4 | `Graphics/Gnm/GnmRenderTarget.h:415` | pitch comes from `CB_COLOR0_PITCH.TILE_MAX` |
| GPCS4 | `Graphics/Gnm/GnmRenderTarget.h:524` | height comes from `CB_COLOR0_SLICE.TILE_MAX` |
| Kyty | `Graphics/GraphicsRun.cpp:1707` | `pitch_div8_minus1` / `height_div8_minus1` naming of the same fields |

These four agree that the field is in eight-pixel tiles, minus one, so `0x0ef` is 1920 pixels of pitch and not 240.
The (ff) BOOTLOG sentence that read it as 240x240 is withdrawn in (fg). No code was copied.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| The (ff) record named a 240x240 target | `0x319` was read as two pixel sizes instead of a pitch in eight-pixel tiles | none | fixed (fg) | `(0x0ef + 1) << 3 = 1920`, matching `regs_targets.h:145` |

## Sweep 2026-12-11 (fh) — is the atlas page drawn onto the presented surface?

`python3 tools/ref_search.py 'DRAW_INDEX_AUTO'` (reused), `'CB_COLOR0_VIEW'`, `'SLICE_START'`.

| Reference | File:line | What it says |
| --- | --- | --- |
| ChonkyStation4 | `GCN/RegisterOffsets.hpp:443` | `mmCB_COLOR0_VIEW = 0xA31B`, so `0x31b` is the view register |
| GPCS4 | `Tools/gc_9_2_1_sh_mask.h:19357` | `CB_COLOR0_VIEW__SLICE_START__SHIFT 0x0` |
| Kyty | `Graphics/GraphicsRun.cpp:1935` | `view.base_array_slice_index = KYTY_PM4_GET(buffer[3], CB_COLOR0_VIEW, SLICE_START)` |
| bbport | `gpu/render/raster_targets.cpp:231` | a colour buffer's `view.slice_start` selects which slice a target write lands in |
| GPCS4 | `Graphics/Gnm/GnmRenderTarget.h:524` | the slice register carries `TILE_MAX`, i.e. a height |

So the register that decides which slice of a target a draw writes is defined and decoded by four checkouts, and the
port reads none of it. **NOT COVERED** by all twenty for `'ATLAS_PAGE'`: no checkout documents a rule for a
full-screen opaque draw that samples a texture nothing in the same frame writes; the (fh) BOOTLOG entry records
that as a measurement, not a rule.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| The atlas page covers the sprite batch | the page draw comes last in stream order, samples `u 0..1` of a 2048x2048 texture, has blend 0 and a full-screen quad, so it replaces every earlier pixel | whether that draw writes the presented slice | open, measured (fh) | `[surf] targets in this frame: 0x01f88900 x2012 0x01fb1600 x50 0x01f9bf80 x1985 0x01fc7680 x49` — the sampled `0x01e71380` is written by nothing in the frame |
| `frame_compare` medians did not move with the picture | `median_lit` is the median over all captured flips, most of which are pre-load black, so it cannot move when the post-load frame improves | none | fixed (fh) | `[surf]`-side capture: `A picture: last_colours=2145 last_lit=65.4% best_lit=65.4% lit_frames=25 median_lit_over_lit=65.4%` |

## Sweep 2026-12-11 (fi) — the colour write mask, and whether the page draw's state is the guest's

`python3 tools/ref_search.py 'CB_TARGET_MASK'` and `'TARGET_MASK'`.

| Reference | File:line | What it says |
| --- | --- | --- |
| ChonkyStation4 | `GCN/RegisterOffsets.hpp:572` | `mmCB_TARGET_MASK = 0xA08E`, so `0x08e` is the mask register |
| ChonkyStation4 | `GCN/Backends/Renderer.hpp:212` | `shader_col_mask = regs[Reg::mmCB_TARGET_MASK]` — one mask word per MRT |
| GPCS4 | `Tools/gc_9_2_1_sh_mask.h:15858` | `CB_TARGET_MASK__TARGET0_ENABLE__SHIFT 0x0` — MRT0's four channel bits |
| Kyty | `Graphics/GraphicsRun.cpp:2053` | `EXIT_NOT_IMPLEMENTED(cmd_offset != Pm4::CB_TARGET_MASK)`, i.e. the register is decoded there |
| Ryty | `libSceAgcDriver/Graphics/src/State.cpp:467` | logs `CB_TARGET_MASK` beside `CB_SHADER_MASK` |

**NOT COVERED** by all twenty for `'page blit ordering'`: no checkout documents a rule for a full-screen opaque
draw that samples a texture nothing in the frame renders. The (fi) entry records the state values instead.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Is the page draw's full-frame cover the port's own substitution? | no: the quad, UV, viewport and mask are the guest's own values | none | settled (fi) | `[surf] page draw #18002 route 2 viewport as the guest wrote from 0x10f raw 44700000 44700000 c4070000 44070000, quad decoded from the guest's attributes` and `CB_TARGET_MASK 0x0000000f (MRT0 0xf)` |
| Is the sampled page ever rendered? | no draw of the whole run names it as a colour target | none | settled (fi) | `[texprov] 0x01e71380 as a colour target over the whole run: 0 draw(s) ... (nothing ever renders into it)` |
| The sprite and the page draw carry identical vertex attributes and identical pixel descriptors | the difference is in vertex-stage constants this record does not carry | dump SH 0x4c..0x5b and the matrix descriptor for both | open, measured (fi) | both list `attr1 uv: (0.0000,0.0000) (1.0000,0.0000) (0.0000,1.0000) (1.0000,1.0000)`, and the sprite lands at `(964,929)-(981,964)` while the page covers `(0,0)-(1920,1080)` |

## Sweep 2026-12-11 (fj) — the base vertex, and where a draw's geometry is read

`python3 tools/ref_search.py 'VGT_INDX_OFFSET'` and `'firstVertex'`.

| Reference | File:line | What it says |
| --- | --- | --- |
| ChonkyStation4 | `GCN/RegisterOffsets.hpp:7036` | `mmVGT_INDX_OFFSET = 0xA102`, so `0x102` is the register |
| ChonkyStation4 | `GCN/Backends/Vulkan/VulkanRenderer.cpp:829` | `const u32 vtx_offs = regs[Reg::mmVGT_INDX_OFFSET];` — the value is passed as a vertex offset |
| GPCS4 | `Tools/gc_9_2_1_sh_mask.h:21118` | `VGT_INDX_OFFSET__INDX_OFFSET__SHIFT 0x0` |
| bbport | `tools/re/pm4_scan_names.py:25` | `0x102:'VGT_INDX_OFFSET'` |
| bbport / fpPS4 | `gpu/third_party/gcn/include/gcn/si_ci_vi_merged_offset.h:7065` | `mmVGT_INDX_OFFSET = 0xA102` |
| ChonkyStation4 | `GCN/Detiler/gnm/types.h:193` | the guest's own structure carries a `firstVertex` field |

Those agree that `0x102` is a *base vertex*, not a byte offset. **NOT COVERED** by all twenty for `'stale base
vertex'`: no checkout documents a guest that leaves the base vertex pointing at another draw's records, which is
what (fj) measures.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| The page draw's full-target quad is not at its own base vertex | its `VGT_INDX_OFFSET` 0x2f8 points at a 2x2 patch with UV 0,0, so the decode falls back to the buffer head, where a full-target scaffold with UV 0..1 sits | the state that tells a chain copy from this page draw | open, measured (fj) | `vertices at the guest's window 760: (750.0,997.0|0.0000,0.0000) ... (750.0,999.0|0.0000,0.0000)` while the draw reports `quad (0,0)-(1920,1080)` |
| Reading the window whenever it has positions blacked the capture | every present-chain copy takes the same path and its window also holds a 2x2 patch | none | reverted (fj) | capture: `frames=73 coloured=0 best_colours=1 median_lit=0.0%` |

## Sweep 2026-12-11 (fk) — is the page draw indexed, and who writes the head?

`python3 tools/ref_search.py 'DRAW_INDEX_2'` and `'indexed draw first vertex'`.

| Reference | File:line | What it says |
| --- | --- | --- |
| GPCS4 | `Tools/Pm4Plugin.py:213` | `0x00000027: 'IT_DRAW_INDEX_2'` — the indexed draw is a different opcode from `0x2d` |
| GPCS4 | `Graphics/Gnm/GnmOpCode.h:9` | `sceGnmDrawIndex` is implemented with `IT_DRAW_INDEX_2` |
| Kyty | `Graphics/Pm4.cpp:65`, `GraphicsRun.cpp:4216` | `IT_DRAW_INDEX_2` names its own handler, `cp_op_draw_index` |
| Ryty | `libSceAgcDriver/Execution/include/Pm4Opcodes.hpp:26` | `{0x27, "DRAW_INDEX_2"}` |

`'indexed draw first vertex'` is **NOT COVERED** by all twenty. The opcodes settle the first question: a draw at
`0x2d` is `IT_DRAW_INDEX_AUTO`, so it has no index buffer and no index-typed offset to drop. (fk) therefore rules out
"the index-buffer start was dropped" by measurement, not by argument.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| The page draw's window holds a different quad from the buffer head | both the sprite and the page draw are `0x2d` with count word 6 and bind the same V# (base `0x1fa3f0000`, 65,536 records), so neither the opcode nor the binding separates them | who writes records 0..5 | open, measured (fk) | `packet op 0x2d count word 6` on both; `of 4096 recorded draw(s), 1481 read the buffer head (vertex 0)` |
| The head is read by 1,481 draws per window of 4,096 | every head reader's own window holds a small patch with UV 0,0 while the head holds `(0,0)-(1920,1080)` with UV 0..1 | a range watch on records 0..5 | open, measured (fk) | `head reader #16386: head positions (0.0,0.0) (1920.0,1080.0), uv (0.0000,0.0000) window 0x1c` (and #16389 `0x2e`, #16391 `0x3a`, #16394 `0x4c`) |

## Sweep 2026-12-11 (fl) — who writes the shared head quad

`python3 tools/ref_search.py 'IT_WRITE_DATA'` and `'WAIT_REG_MEM'`.

| Reference | File:line | What it says |
| --- | --- | --- |
| GPCS4 | `Tools/Pm4Plugin.py:226`, `Graphics/Gnm/GnmOpCode.h:102` | `IT_WRITE_DATA = 0x37`, the command-stream write |
| Kyty | `Graphics/Pm4.cpp:73`, `GraphicsRun.cpp:3468` | `IT_WRITE_DATA` named and handled |
| bbport | `gpu/third_party/gcn/include/gcn/si_ci_vi_merged_pm4_it_opcodes.h:56` | `IT_WRITE_DATA = 0x37` |
| GPCS4 | `Tools/Pm4Plugin.py:231` | `0x3c: 'IT_WAIT_REG_MEM'` |
| ChonkyStation4 | `GCN/RegisterOffsets.hpp:1332` | `mmCP_WAIT_REG_MEM_TIMEOUT` — the wait is a register, not a draw |

A command-stream write was the alternative explanation for the head quad's content. **NOT COVERED** by all twenty for
`'vertex buffer head ownership'`: no checkout documents a guest that rewrites one shared vertex quad for a thousand
draws a frame, which is what (fl) measures.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Is the shared head quad a static template? | no: the guest writes it in its own code | none | settled (fl) | `[writewatch] vertex-head: store 1 at 0x6001fb9f8000 (offset 0x0 of 0xc0), ... during libc.memcpy from guest 0x3a1ccd` |
| A GPU probe could not arm while the front-end's two spans were held | `P2_WRITE_RANGES` was 2 and both slots were taken | none | fixed (fl) | the same run before the change armed nothing; after it, the `vertex-head` line above |

## Sweep 2026-12-11 (fm) — how a pixel program's trampoline names its body

`python3 tools/ref_search.py 'S_SWAPPC_B64'` and `'shader user data'`.

| Reference | File:line | What it says |
| --- | --- | --- |
| orbital-qemu | `hw/ps4/liverpool/gca/gcn.h:137`, `gfx_7_2_enum.h:2621` | `S_SWAPPC_B64` exists as an SOP1 opcode (`30` / `SQ_S_SWAPPC_B64 0x21`) |
| shadPS4 | `src/shader_recompiler/frontend/opcodes.h:118`, `:1523` | the same opcode, numbered `33` in its map |
| bbport | `docs/parallel_gpu.md:344` | user data reaches a shader through `Shader::Info::UserData()` |
| opengnm | `docs/guides/command-buffers.md:273` | user-data registers are how resources are bound to a stage |

**NOT COVERED** by 12 of the 21 checkouts for `'S_SWAPPC_B64'` (EmuFive, Kyty, OrbisGL, PopCapFramework,
Ryty, liborbis, obliteration, oosdk_libraries, opengnm-stack, peggle2recomp, uplift, vulkan-ps4) and by
15 for `'shader user data'`. No checkout documents **where a PS trampoline's body address sits**, which is
the fact the next measurement needs; the port's own vertex-stage answer (`SH 0x4c:0x4d`, measured in (fb))
is the only one on record here.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Are the page's writes attributed to a different colour target than the sampler reads? | no: nothing in the region is a colour target at all | none | settled (fm) | `[texprov] other colour targets in the same 1 MiB region (0x1e..): none` |
| Is the sampled T# stale for the page draw? | open: the bound program word decodes with no `IMAGE_SAMPLE`, but it is a trampoline | needs the PS body address | open (fm) | `[surf] page draw #18014 bound program word: sample no srsrc 0 ssamp 0` |
| Can the composite be gated on "the program samples an image"? | the flag describes the trampoline, not the body | none | rejected (fm) | gating it gave `frames=39 coloured=0`, 0.0 % lit |
| Reading the guest image without a decompiler | no tool | none | fixed (fm) | `scripts/ghidra.sh decompile 0x3a1ccd` → `FUN_003a1c80 at 003a1c80 (164 bytes)` |

## Sweep 2026-12-11 (fo) — a draw with a valid count whose positions read zero

`python3 tools/ref_search.py 'attribute fetch'` and `'VGT_INDX_OFFSET'`.

| Reference | File:line | What it says |
| --- | --- | --- |
| shadPS4 (vendored mesa) | `externals/mesa-kosmickrisp/externals/mesa/src/imagination/vulkan/pvr_arch_cmd_buffer.c:5621` | phrase "vertex attribute fetch", about buffer tails |
| shadPS4 (vendored mesa) | `.../src/kosmickrisp/vulkan/kk_shader.c:933` | vertex attribute fetch through argument buffers |
| orbital-qemu | `hw/ps4/liverpool/gca/gfx_7_2_d.h:2338` | `mmVGT_INDX_OFFSET 0xa102` |
| orbital-qemu | `hw/ps4/liverpool/gca/gfx_7_2_sh_mask.h:15477` | `VGT_INDX_OFFSET__INDX_OFFSET_MASK 0xffffffff` |
| shadPS4 | `src/core/devtools/gcn/gcn_context_regs.cpp:24` | names the register |

`'attribute fetch'` is **NOT COVERED** by 18 of 21 checkouts; `'VGT_INDX_OFFSET'` by 12. The mask is
the full word, so the register is an index offset, not a window — (fj)'s blanket window retry stays
reverted. No checkout documents the state (fo) measured: a draw with `nverts 6` and opcode `0x2d`
whose fetched positions are all zero.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| The frame stays the atlas page for the whole run | the 2,893 composite draws of a frame are refused with a zero quad, so only the page draw reaches a flip buffer | vertex fetch for `submission 8 route 0` | open (fo) | `[surf] targets in this frame: 0x01f9bf80 x1429 0x01f88900 x1464` and `quad (0,0)-(0,0) uv MISSING ... SKIPPED` |
| Is the present path presenting the wrong buffer? | no: the flip copies the composed offscreen, which is empty | none | settled (fo) | `[target] present source 0x01f88900 is not a registered flip buffer`; `[surf] the draw before the present is #3033 cb 0x01fb1600 <- 0x01f88900 composed` |
| Can a colour target be read back at the present? | the compose path writes the 256-byte-unit form with the mapping tag, not the raw word | none | fixed (fo) | `P2_TARGET_PPM` resolves at `0x1f8890000` / `0x1f9bf8000` |

## Sweep 2026-12-11 (fq) — the composite is a stack of full-target quads

`python3 tools/ref_search.py 'VGT_INDX_OFFSET'`. Hits: orbital-qemu
(`hw/ps4/liverpool/gca/gfx_7_2_d.h:2338` `mmVGT_INDX_OFFSET 0xa102`, `gfx_7_2_sh_mask.h:15477`
`VGT_INDX_OFFSET__INDX_OFFSET_MASK 0xffffffff`) and shadPS4
(`src/core/devtools/gcn/gcn_context_regs.cpp:24`). **NOT COVERED** by 12 of 21. No checkout documents
a frame built as a stack of opaque full-target quads whose last layer is an atlas page.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Do the composite draws fetch no geometry? | no: the fetch is faithful (`dfmt 13` positions, `dfmt 11` UVs, stride 32, tagged base `0x6001fb9f8000`) | none | settled (fq) | `[fetch] vertex 1: pos ok (1920.000,0.000,0.000,1.000) uv ok (1.0000,0.0000)` |
| Are the composite targets empty? | no: they hold the atlas (1,361,568 non-black, 41,437 colours) | none | corrected (fq) | `P2_TARGET_PPM` at run end: `1361568 non-black of 2073600` |
| Which UV rect does a full-target composite draw carry? | open: the port samples the shared head quad's UV 0..1 | needs the draw's own attribute rect | open (fq) | port samples `0x01e71380` with UV 0..1 |

## Sweep 2026-12-11 (fr) — which buffer holds the frame, and who writes it

`python3 tools/ref_search.py 'display buffer'`. Hits: resogun-recomp `docs/development.md:150`
(display buffers written through `runtime_game_widen`), shadPS4 vendored mesa
`externals/mesa-kosmickrisp/.../pvr_instance.c:147` and `.../pvr_srv_bo.h:135`, vulkan-ps4
`src/vk_ps4_swapchain.c:4` (swapchain display buffers). **NOT COVERED** by 9 of 21: EmuFive, OrbisGL,
PopCapFramework, fpPS4, obliteration, oosdk_libraries, orbital-qemu, peggle2recomp, uplift.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Does the compose sample the draw's own T# and UV rect? | yes: both are the guest's own | none | settled (fr) | `[cend] #71238 -> cb 0x01f9bf80 (offscreen), T# 0x01f88900 1920x1080 dfmt 10, own uv yes (0.0000,0.0000)-(0.9919,0.6101)` |
| Why is the atlas on screen? | the guest draws it full-target at UV 0..1 into `0x01f88900` (#60988) and then only copies buffers | none | measured (fr) | `[cend] the last atlas draw of the run: #60988 ... T# 0x01e61380 4096x4096 dfmt 37, own uv yes (0.0000,0.0000)-(1.0000,1.0000), covers 1` |
| Does any UI draw happen late in the run? | no: the last sixteen textured draws are all full-target copies | none | measured (fr) | the `[cend]` ring, all `kind 2`, targets `0x01f9bf80`/`0x01f88900`/flip buffers |

## Sweep 2026-12-11 (fs) — a file stream that stops with its handle open

`python3 tools/ref_search.py 'sceFiosFHRead'`.

| Reference | File:line | What it says |
| --- | --- | --- |
| fpPS4 | `tools/ps4libdoc/known_names.txt:30350` | `sceFiosFHRead` and `sceFiosFHReadSync` exist as exports |
| resogun-recomp | `src/import_names.inc:112` | `{"Bn2ZF4ZjeuQ#libSceFios2","sceFiosFHReadSync"}` |

The sweep found the export **named**, not an implementation: **NOT COVERED** by 16 of 21, including
shadPS4 and Kyty, for a stream that stops mid-file with the handle open and the reader threads waiting.
No checkout documents that state, so the port has to measure it here.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Are command-buffer submissions dropped? | no: the frame count is `P2_FLIP_EVERY` sampling | none | settled (fs) | 6,000 flips at 120 s, `1780 command buffer(s) decoded` |
| Why does the front end never draw the title UI? | the asset stream stops at `0x13337000` bytes with the handle open | the stopping `sceFiosFHRead` | open (fs) | `30 s: 484 read(s), 0x13317000` vs `60 s: 492 read(s), 0x13337000` |
| Is the app-state machine the blocker? | no: forcing transitions makes the picture worse | none | settled (fs) | `P2_GPU_STATE_TOGGLE=1500`: 21 transitions, 14 of 16 frames black |

## Sweep 2026-12-11 (ft) — a host-side byte allowance that drops draws

`python3 tools/ref_search.py 'scheduler budget'`: **NOT COVERED** by all 21 checkouts — no reference drops
guest draws by a host byte allowance. The mechanism is this port's own (`compose_budget_bytes()`,
`P2_GPU_COMPOSE_BUDGET_MB`, 8 MB per flip), so it cannot be justified by any reference and is measured
here instead.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Why does only one draw per flip show? | the 8 MB/flip composition allowance is smaller than one 1920x1080 target (8.29 MB) | none | measured (ft) | `[compose] 200000 draw(s): ... 190732 skipped ...` |
| Is the allowance what decides the picture? | yes: raising it changes the frame from the atlas to a flat colour | none | measured (ft) | `P2_GPU_COMPOSE_BUDGET_MB=512`: `flip-0440.png colours 2 lit % 100.0` |
## Sweep 2026-12-11 (fu) — a host-side per-flip composition allowance

`python3 tools/ref_search.py 'compose budget'`: **NOT COVERED** by all 20 checkouts (ChonkyStation4,
EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration,
oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift,
vulkan-ps4). No reference drops guest draws by a host byte allowance, so the behaviour `compose_budget_ok()`
selects can only be graded from a run of this port.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Does the allowance decide the picture at the same flip? | yes: 8 MB presents the atlas sheet, 128 MB presents one white colour | none | measured (fu) | flip 500: `out/f8d/frame-0000.png` 4,849 colours at 65.7 % lit; `out/f128d/frame-0000.png` 1 colour at 100.0 % |
| What is the flat colour (ft) reported? | a full-target textured quad of the 2048x2048 `dfmt 37` page `0x01e71380` with its own UV 0..1 and blend 0, not a fill | none | corrected (fu) | `[tail]   #23431 -> cb 0x01f9bf80 ..., T# 0x01e71380 2048x2048 dfmt 37, kind 2 covers 1 uv yes (0.0000,0.0000)-(1.0000,1.0000), blend 0 ..., route quad, after 00ffffff fbffffff ffffffff` |
| Is that page's white the port's decode or the guest's draw? | open: the dump caps at two atlases and never wrote the 2048 page | the decode-vs-raw comparison | open (fu) | only `out/atlas-01e61380-4096x4096.rgba` exists after a 60 s run at 128 MB |
## Sweep 2026-12-11 (fv) — a white alpha-mask page behind a full-target quad

`python3 tools/ref_search.py 'alpha mask page'`: **NOT COVERED** by all 20 checkouts (ChonkyStation4,
EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration,
oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift,
vulkan-ps4). No reference composites a game's UI from a white alpha-mask page, so the page's meaning had to
come from this guest's own draw and its own texture bytes, which is what the tail and the dumps measured.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Is the white frame the port's decode? | no: the page is white in the guest's own blocks | none | settled (fv) | independent BC3 decode of `out/atlas-raw-01e71380.bin`: one RGB value `(255,255,255)` on 4,194,304 samples; port decode: 256 values, every RGB `ffffff` |
| Why does the same page look different at 8 MB? | the allowance admits the 4096 sheet's blit and drops the 2048 mask's quads | the composition allowance | measured (fv) | flip 500: 8 MB 2,145 colours at 65.4 % lit (the sprite sheet, inspected), 128 MB one colour at 100.0 % |
| Why is no title frame ever produced? | the app never installs the front-end screen, so no title scene exists | the controller phase byte, set only after its state-2 body advances | measured (fv) | 30 of 30 `[gate]` samples: `phase(0x1c)=0`, `inner(0x20)=2`, `gate=0`, `C=0` |
## Sweep 2026-12-11 (fw) — the front-end screen switch and its type-0xc message

`python3 tools/ref_search.py 'screen router switch'`: **NOT COVERED** by all 20 checkouts
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4). No reference models this engine's screen router or its message protocol, so
the gate had to be measured on this guest with the code-count probe and the image's own call sites.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Does the controller's message entry ever run? | yes: 40 hits, but message types `0x2`/`0x5`/`0x23`, never the `0xe` its messenger forwards | the type-0xe sender | measured (fw) | `code count summary: 40 hit(s) at guest 0x351370`, page faulted 2,357 times elsewhere |
| Do the state setters or the flag setter run? | no: all three read 0 hits with the trap in force | the task callback the messenger would invoke | measured (fw) | `0x403630d0`: 0 hits, 606,049 faults elsewhere; `0x4033593a`: 0, 3,792; `0x40335a26`: 0, 3,927 |
| Does the app's screen-switch handler run? | the handler runs; its type-0xc branch does not | the type-0xc message with payload `0x71` | measured (fw) | `0x402ff57f`: 8 hits, 824 faults; `0x402ff586`: 0 hits, 802,843; `0x402ff59a`: 0 hits, 789,118 |
| Does the screen switch itself run? | no: 0 hits with the trap in force | the branch above | measured (fw) | `0x40806df0`: 0 hits, 351,073 faults elsewhere; two call sites only, `0x402ff5b4` and `0x402ff9b7` |
| Is the router missing? | no: it is found with index 1 and an 8-record table | none | corrected (fw) | `[route] present sw.router ... id(0x78)=1 table(0x30)=0x... n=8 cap(0x40)=0x...` |
## Sweep 2026-12-11 (fx) — the producer of the type-0xc message

`python3 tools/ref_search.py 'message producer screen id'`: **NOT COVERED** by all 20 checkouts
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4). No reference models this engine's message protocol, so the producer was
measured on this guest.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Is the app switch handler entered? | yes: 40 hits (limit), types `0x3`, `0x5`, `0x23` | the type-0xc sender | measured (fx) | `0x402ff510`: 40 hits, page 0x402ff000 faulted 4,300 times elsewhere |
| Does the switch reach the mode the branch needs? | yes: `mode(0x220)=1` in 14 of 21 samples, `=0` in 7 | none | measured (fx) | `P2_APP_STATE=1 P2_APP_STATE_MS=1000`, 30 s, 21 switch samples |
| Does the type-0xc branch run? | no: 0 hits with the trap in force | the type-0xc message | measured (fx) | `0x402ff586`: 0 hits, 532,587 faults elsewhere; `0x402ff59a`: 0 hits, 527,118 |
| Does the screen switch run? | no: 0 hits with the trap in force | the branch above | measured (fx) | `0x40806df0`: 0 hits, 231,907 faults elsewhere |
| Does the app subscribe to type 0xc? | yes: the initializer registers `0xa`-`0xe` through `0x40806620` | none | measured (fx) | `0x4034ffc4` stores `0xc` and calls `0x40806620` |
| Is the payload an image constant? | no: 0 immediate `0x71` stores (32-bit or 16-bit), 41 immediate `0xc` stores, no pair within 64 bytes | the run-time sender | measured (fx) | image scan of `out/disasm/load0.bin` |
## Sweep 2026-12-11 (fy) — the message send wrapper and its type

`python3 tools/ref_search.py 'message send wrapper type'`: **NOT COVERED** by all 20 checkouts
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4). No reference models this engine's message wrappers, so the producer door was
measured on this guest.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Does the app message entry run? | yes: 5,000 deliveries (limit) in 40 s | none | measured (fy) | `0x402fb300`: 5,000 hits, page 0x402fb000 faulted 250,014 times elsewhere |
| Does any delivery carry type 0xc? | no: types `0x1` 1,258, `0x2` 1,257, `0x3` 1,239, `0x23` 1,239, `0x5` 2, `0x4` 2, `0x9` 1, `0x8` 1, `0x6` 1 | the type-0xc sender | measured (fy) | `P2_CODE_COUNT_ALL=1` tally of 5,000 hits |
| Who calls the entry? | eight wrappers: `0x403013fb`, `0x403014dc`, `0x4030162e`, `0x40300fb7` (49 each), `0x40303c79`, `0x403039cc`, `0x4030380c`, `0x4030102c` (1 each) | none | measured (fy) | `ret=` field of the 200-hit run |
| Does the image build type 0xc? | no: 264 immediate-type wrappers, types `0`-`0x23` without `0xc` | the missing sender | measured (fy) | image scan of `out/disasm/load0.bin` |
| Is `0x40806620` a registration call? | no: it is a vector push; `0x4034ffc4` pushes `0xa`-`0xe` into `app+0x78` | none | corrected (fy) | disassembly of `0x40806620` |
## Sweep 2026-12-11 (fz) — the message builder and its type source

`python3 tools/ref_search.py 'message builder string assign type field'`: **NOT COVERED** by all 20
checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4). No reference models this engine's message builders, so the last lead was read
on this guest.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Is `0x40765400` a message builder? | no: it is a wide-string assign into message `+0x18`, with 463 direct callers | none | closed (fz) | image read of `0x40765400`; `P2_CODE_COUNT=0x40765400` 15 hits, 6,563,538 faults elsewhere |
| Does its caller send type 0xc? | no: `0x40303ae0` writes the literal `5` at `0x40303b85` and `0x40303c02` | none | closed (fz) | wrapper 2 hits, 272 faults elsewhere; send site `0x40303c59` 1 hit, 273 faults elsewhere |
| Do register-fed wrappers supply 0xc? | not to the app: the entry funnel saw 5,000 deliveries with nine types and never `0xc` | none | closed (fz) | 110 register-type wrappers, 100 direct sites; `0x402fb300` 5,000 hits, 250,014 faults elsewhere |
| Does the type-0xc branch run? | no: 0 hits with the trap in force | the missing message | closed (fz) | `0x402ff586`: 0 hits, 535,074 faults elsewhere; `0x402ff59a`: 0 hits, 533,306 |
| Does the screen switch run? | no: 0 hits with the trap in force | the branch above | closed (fz) | `0x40806df0`: 0 hits, 236,805 faults elsewhere |

### 2026-12-11 (ga) - the save-data library and the title transition

| Pattern | Hits | NOT COVERED |
| --- | --- | --- |
| `sceSaveDataDirNameSearch` | `ChonkyStation4/OS/Libraries/SceSaveData/SceSaveData.cpp:25,197`; `GPCS4/SceModules/SceSaveData/sce_savedata.cpp:22`, `sce_savedata_export.cpp:12`; `Ryty/core/libs/prx/libSceSaveData.native/Export.cpp:264,297`; `bbport/src/runtime_savedata.c:359`, `src/import_names.inc:440`; `fpPS4/tools/ps4libdoc/known_names.txt:35251`; `resogun-recomp/tools/ps4_names.txt:1490`; `shadPS4/src/core/libraries/save_data/savedata.h:103,105` | EmuFive, Kyty, OrbisGL, PopCapFramework, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, uplift, vulkan-ps4 |

**What the references say.** The search is covered by six implementers. shadPS4
`src/core/libraries/save_data/savedata.cpp:807-830` is the behaviour this pass implemented: `OK` with
`hitNum = 0` when the title's save folder does not exist, `NOT_INITIALIZED` before `Initialize`, and
`PARAMETER` for a null or out-of-range argument; `:1225-1241` initializes idempotently. The two
record layouts are that file's own structs (condition 0x40 bytes, result 0x38 bytes), and
`savedata_error.h:8-25` supplies the 0x809Fxxxx values.

**What that does not cover.** No checkout implements the engine's own save screen, which is what the
title transition waits on: the drain at `0x4039ec60` needs bit `0x40` of `driver+0x1e4`, whose only
writer `0x403a03c3` sits in `0x403a03a0` behind the engine's save-data wrapper. That is guest code and
stays a guest-side question.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| `sceSaveDataDirNameSearch` answered 0 with no output | unimplemented import (0 = `OK`) | none | fixed (ga) | `[hle] sceSaveDataDirNameSearch: user 1, key 0, order 1, dirNamesNum 1024 -> 0 hit(s)`; the three NIDs are gone from the unimplemented tally; `ctest savedata` |
| The title transition delegate never runs | the drain needs `driver+0x1e4` bit `0x40`, and its only writer `0x403a03a0` has 0 hits: no save-data dialog is opened in this session | the engine's save screen | open (ga) | `P2_BREAK_GUEST=0x3a03a0,0x39ec60`: `0x39ec60` 1 hit, `0x3a03a0` 0 hits; `driver1e4=0x00` in every sample |
| The (fw)-(fz) producer counts | taken with the app parked in its sign-in notice (no pad press) | input | corrected (ga) | with `P2_PAD_SCRIPT` the switch leaves mode 1 and the guest submits 61,259 draws in 25 s against 18,457 without a press |

### 2026-12-11 (gb) - the present chain's source record and the zero tint

| Pattern | Hits | NOT COVERED |
| --- | --- | --- |
| `budget skip present source` | none | all 18 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4) |

**What the references say.** Nothing: the byte allowance and the "surface the frame is built from"
record are this port's own accounting, not a PS4 behaviour. shadPS4 and the other recompilations
execute every draw the guest submits, so they have no equivalent of either.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| The frame's source draws are all `budget-skip` | `compose_try()` recorded the draw's target word as the present source, so `xf_present_paints()` never matched the surface the frame samples | none to identify | open (gb) | `P2_FLIP_TAIL=24`: 24 draws into `0x01f9bf80` <- `0x01f88900` all `budget-skip`, then the copy `after 00000000` |
| Correcting that record clears the frame and halves the rate | each of those draws carries `tint (0.00 0.00 0.00 0.00)`, so the executed blit writes black; and 24 full-target blits per flip cost more than the frame budget | the tint decode | measured, reverted (gb) | 46.9 -> 15.5 flips/s (press) and 50.9 -> 34.4 (default), frames 1 colour; repeat-collapse recovered 32.7/s only; revert restores 713 flips at 50.9/s |
| Zero tint on the frame's own blits | unread: the program's colour multiply names SGPRs that read 0 | none | open, next | tail prints `tint (0.00 0.00 0.00 0.00)` on every such draw |

### 2026-12-11 (gc) - the tint coefficient and the refused composite draws

| Pattern | Hits | NOT COVERED |
| --- | --- | --- |
| `no scalar load colour multiply user data` | none | checkouts with a user-data model only (see below) |

**What the references say.** shadPS4 keeps the register file and evaluates `V_MUL_F32` with
`SOperand9` (`third_party/refs/shadPS4/src/shader_recompiler/frontend/opcodes.h:222`), so the
encoding this pass decodes is confirmed there. What it cannot answer is what the guest means by a
user-data word in that slot: shadPS4 feeds the guest's own user SGPRs straight in, and Peggle 2 writes
zeros and a V# descriptor there. The rule shipped here - a coefficient must be one the program
fetched with its own `S_LOAD`, not raw user data - is this port's own decision and is marked as such.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Composite written black | the colour multiply reads `s2..s5` = raw user data (zeros and the V# base/size), and no 1.0 exists in the window | none | fixed (gc), `libgnmdriver.c:6808` | `[quad] ... 0 misread -> 1 1 1 1` |
| Frame's source draws skipped | present-source record held the draw's target | none | fixed (gc), `libgnmdriver.c:8941` | 24 draws per flip now route `quad`, not `budget-skip` |
| 24 identical full-target blits per flip | no repeat rule | the exemption | fixed (gc), `libgnmdriver.c:9160` | press run 56.1 flips/s (`out/logs/gd8.log`) |
| Both frame surfaces stay zero | the draws into `0x1f88900` and `0x1f9bf80` fall through to `refused` (quad, fill, blit and copy all declined) | which executor declines, and why | open, next | `P2_FLIP_TAIL=24` in `out/logs/gd8.log`: `#18499 ... route refused`, `#18522 ... after 00000000` |

### 2026-12-11 (gg) - the refused routes into the frame surface

| Pattern | Hits | NOT COVERED |
| --- | --- | --- |
| `no UV rect vertex window fill covers nothing` | none | all 18 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4) |

**What the references say.** Nothing: every reference recompiles the guest's draws with a real GPU
pipeline, so "the port could not place this quad" does not exist there. The gap is the port's own
vertex-window model.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| `0x01f88900` never written | the only draws that target it are `kind 0`, `covers 0` fills, and `quad_exec(..., NULL, ...)` writes nothing for them | the draw's rect in constant data | open (gg) | `[refuse] #52 ... kind 0 covers 0 uv 0 ... fill declined` |
| Composite blits read an empty source | they sample `0x01f88900`, which is empty, so they copy zero | the row above | open (gg) | `[refuse] #51 ... row copy declined: source holds no pixels` |
| Repeat-collapse hides the second blit | an identical earlier blit in the same flip already ran | none | by design, `:10505` | `quad declined (not called)` for `kind 2` shapes |
| Frame stays one colour | all of the above | the rect decode | open, next | 17 flips, median 1 colour, 0.0 % lit (`out/ge2`) |

### 2026-12-11 (gi) - the visual guard and the opaque clear

| Pattern | Hits | NOT COVERED |
| --- | --- | --- |
| `opaque black written pixel surface holds no pixels` | none | all 18 checkouts |
| `guard source holds no pixels alpha` | none | all 18 checkouts |

**What the references say.** Nothing. shadPS4 issues every draw
(`third_party/refs/shadPS4/src/video_core/renderer_vulkan/vk_rasterizer.cpp:188`) and never inspects a
surface's bytes to decide whether to draw, so the guard is this port's own device.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| guard reports empty on painted bytes | its scan (`:10633`) reads alpha and still finds zero, while `xf_resolve_gcn` reads `ff000000` at three points: pointer or stride of the guard's `src` diverges | none | open (gi) | `[refuse] #51 source ... ff000000 ff000000 ff000000` beside `row copy declined: source holds no pixels` |
| the painted chain is one flip wide | the guest clears again and the guard refuses the next composite blit | the row above | open (gi) | `#18787 ... after 00ffffff`, then the dump at draw 18900 is one colour |
| atlas page over the screen | the page draw is a full-target quad with UV 0..1, so it paints the sheet, not the scene | the per-draw rect | open (ez, gi) | `#17067 ... T# 0x01e71380 2048x2048 ... uv yes (0,0)-(1,1)` |

### 2026-12-11 (gj) - the guard grid and the rate floor

| Pattern | Hits | NOT COVERED |
| --- | --- | --- |
| `probe grid row stride surface content check` | none | all 18 checkouts |
| `surface content probe alpha` | none | all 18 checkouts |

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| guard reads a painted surface as empty | it samples rows 0, 64, 128 ... and the painted rows are 270/540/810 | none | open (gj), `:10630` | `[refuse] #51 source ... ff000000 ff000000 ff000000` with `source holds no pixels` |
| default rate 33.6-34.9 flips/s against a 50.9 baseline | the present-source exemption admits the frame's own full-target blits; the repeat rule does not catch the alternating pattern | the rate work | open (gj), regression from (gc) | `out/logs/gc3.log` 50.9 at 4.4; `out/logs/gk3.log` 34.9 at 5.61 |
| frame one colour | the composite copies a surface the guard refuses, then the guest clears again | the two above | open (gj) | `out/gj1`: 30 flips, median 1 colour, 0.0 % lit |

### 2026-12-11 (gl) - the blit dedupe and the clear after the copy

| Pattern | Hits | NOT COVERED |
| --- | --- | --- |
| `dedupe repeated blit frame serial` | none | all 18 checkouts |
| `skip identical copy frame` | none | all 18 checkouts |

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| redundant full-target blits | the dedupe was limited to dfmt 10, so the dfmt 37 page blits repeated 24x per flip | none | fixed (gl), `:10505` | `[dedupe] 7000 ... skipped` in `out/logs/gl1.log` |
| default rate under 50 | host descheduling, not composition | none | open (gl) | `longest submission ... 23.0 ms was descheduled`; compose 5.0+7.8+2.8 ms per 2000 draws |
| painted frame goes black again | a later write clears the presented surface after `#18787` | the clear's writer | open, next | `#18787 ... after 00ffffff`, then `out/gi_18900` one colour |

### 2026-12-11 (gm) - the uniform frame and the tiled page

| Pattern | Hits | NOT COVERED |
| --- | --- | --- |
| `dfmt 37 tiled texture sample tile 13` | none | all 18 checkouts |
| `TileMode tiled texel address` | none | all 18 checkouts |
| `TileMode` | shadPS4 `src/video_core/texture_cache/tile_manager.h:25`; vulkan-ps4 `src/vk_ps4_command.c:297` | EmuFive, OrbisGL, PopCapFramework, liborbis, obliteration, oosdk_libraries, opengnm-stack, peggle2recomp, uplift |

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| painted frame is one uniform colour | the page `0x01e71380` (4096x4096, `dfmt 37`, `tile 13`) is sampled as a linear texture, so every texel reads one value | the tiled decode | open (gm) | `out/gm_18800` 1 colour at 100.0 % lit; `#19683 ... route blit, after 00ffffff` |
| default rate 30.9 flips/s against 50.9 | not host load: the new run has the lower load (3.25 against 4.4) | the per-flip cost | open (gm) | `out/logs/gn2.log` 30.9 at 3.25; `out/logs/gc3.log` 50.9 at 4.4 |
| frame alternates black/white flip to flip | the guest clears, then paints; the dump lands on either side | the two above | open (gm) | `out/gm_18850` 0.0 % lit between two 100.0 % dumps |

### 2026-12-11 (gn) - the repeat must match the route

| Pattern | Hits | NOT COVERED |
| --- | --- | --- |
| `skip identical copy route` | none | all 18 checkouts |

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| skipping a repeat can erase the frame | the record's signature matches draws that took another route, so the skipped blit was the one that painted | the route in the record | open (gn) | 44.9 flips/s but `out/go_18800` 0.0 % lit, against 30.9 flips/s with 100.0 % lit |
| the painted flip cannot be addressed by draw number | pad timings are wall-clock, so the guest draw count moves between runs | none | open (gn) | `out/gm_18800` 100.0 % lit, `out/go2_18800` 0.0 % lit, same tree |

### 2026-12-11 (gq) - the route-aware skip

| Pattern | Hits | NOT COVERED |
| --- | --- | --- |
| `route aware dedupe writer kind` | none | all 18 checkouts |

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| skipping a blit repeat removes the painter | the page blits are blits, so a blit-route rule suppresses them | which repeat may be skipped | open (gq) | 55.5 flips/s at load 6.70 but `out/gq1`, `out/gq2`, `out/gq4` all 0.0 % lit |
| the event capture never fired | no page paint happened in that run, because the skip removed it | the rule above | open (gq) | `out/logs/gq1.log` writes only `flip #25`, `#50`, ... |

### 2026-12-12 (gt) - a repeat answered is not a refusal

| Pattern | Hits | NOT COVERED |
| --- | --- | --- |
| `repeat draw skip identical blit` | none | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4 |
| `compose draw answered not refused route` | none | the same 20 checkouts |

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| the presented frame is a cleared buffer | a present copy the repeat rule answered returned 0, and `compose_try()` uses that value as "this draw composed the buffer", so the flip's repair path refilled the buffer from an empty source | the return contract of the repeat rule | **fixed (gt)**, `libgnmdriver.c:10548` | A/B at `P2_FLIP_AT_DRAW=19000`: `out/gtA` 1,471 colours at 99.7 % lit against `out/gtB` 1 colour at 0.0 % lit |
| the frame is the UI glyph page | the guest's own last full-target draw paints a white page over the glyph runs | which draw, and its own target mask | open (gt) | `out/gtA/flip-0474.png` viewed: white page with coloured text runs |
| the rate cannot be re-measured on this host | 2 CPUs, and the agent process holds 1.8 of them | a quiet host | noted (gt) | 22.3 flips/s with the fix and 26.9 without, same window; the 50 floor is recorded at (fa) |

### 2026-12-12 (gu) - the exact-copy alias and the frame dump

| Pattern | Hits | NOT COVERED |
| --- | --- | --- |
| `RECTLIST rect list primitive` | none | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4 |
| `VK_PRIMITIVE_TOPOLOGY rectangle expand` | none | the same 20 checkouts |

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| the presented frame is a buffer the port never wrote | `quad_exec()` set the exact-copy alias and `compose_try_inner()` cleared it in the same call, so the flip read untouched memory | the alias contract | **fixed (gu)**, `libgnmdriver.c:10578` | A/B at flips 471-473: 2,066,357 non-black pixels with the fix, 0 non-black reverted (`out/gx2`, `out/gx3`) |
| every frame capture is black while the flip metric has content | `dump_frame()` read `p->buffers[index]` and ignored `p2_gnm_present_alias()`, which the flip measurement follows | the alias above | **fixed (gu)**, `libvideoout.c:4237` | `frame 2 ... 0 non-black` (reverted) against `frame 1 ... 2,066,357 non-black` (with the fix) |
| the page is the glyph atlas, not the title screen | the app installs no screen (fz) | a screen install | open (gu) | `out/gx2/frame-0001.png` viewed: white page with coloured glyph runs; reference `frame-0039.png`: clouds, logo, PLAY |
| a glyph block shows a slice of a whole atlas row | the glyph quads' UV attributes may be fetched from the wrong vertex window | the draw's own `VGT_INDX_OFFSET` | open, next | not yet measured; `P2_GPU_UI_TRACE=1 P2_FLIP_AT_DRAW=19000` |

### 2026-12-12 (gv) - alias ownership

| Pattern | Hits | NOT COVERED |
| --- | --- | --- |
| `alias ownership present buffer written` | none | ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4 |

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| an aliased draw was recorded as a write | `surface_note()` ran for every quad, including the alias that writes nothing | the alias contract | **fixed (gv)**, `libgnmdriver.c:10589` | build clean, `ctest` 23/23, `out/gy1` frames 472-473 carry 2,066,357 non-black pixels |
| a stale alias could outlive its buffer | the alias was only cleared by a composed write, not by a refused or budget-skipped one | the alias contract | **fixed (gv)**, `:10045`, `:10620` | `frame 1 at flip 471` presents the guest's clear, as intended |
| the per-quad loop could break the 0/1/2 answer | dead code after `return wrote;` did `wrote |= quad_exec_one(...)` | none | **fixed (gv)**, `:7173` | deleted; build warning-clean |
### 2026-12-12 (gz) - the glyph rows are head-fallback stretches of the font page

`P2_GPU_UI_TRACE` now prints every draw that samples the 2048x2048 font page past the 40-draw cap, and
a `[page]` block prints a full-target draw's own `VGT_INDX_OFFSET` window beside the head it fell back
to. The sweep for the rule that would tell those windows apart is below.

| the rows of glyphs inside every sprite | 42 full-target draws per flip sample the whole 2048x2048 font page with UV 0..1, each reading the buffer head because its own `VGT_INDX_OFFSET` holds another draw's 2x2 px patch with no UV rectangle | the state that makes a window belong to the draw (ng) | **open, measured (gz)** | `[place] draw #22936: quad (0,0)-(1920,1080) uv (0,0)-(1,1) src 2048x2048`; `[page] draw #22936: first 0 window 550`, window a 2x2 px quad at (281,999) UV (0,0), head (0,0)-(1920,1080) UV 0..1 |
| narrowing the head fallback empties the page | the same fallback is the only writer of the page's art draw (`#21834`, window 4, same constant UV) | the window-to-draw state above | **reverted (gz)**, both variants measured | `out/ha3`/`out/ha4`/`out/ha6`: 0 frames with content, 402-477 flips; baseline `out/hb3` 2,066,357 non-black at flip 450; revert `out/ha8` restores 2,066,357 at flips 450 and 475 |
| the per-draw rectangle is not in the constant data | `buffer 0x01ffe000` reads 16 zero floats and the VS user block is identical across consecutive draws | the vertex program's own arithmetic (ng) | **measured (gz)** | `[place] draw #22859..#22862: VS user data 07ffff88 00006000 077ffe98 00006000 0 ...`; `buffer 0x01ffe000 first 16 floats: 0 ...` |
| font page full-target stretch window stale | no checkout has the window-to-draw rule | none | `NOT COVERED` by all 20 checkouts (gz) | `python3 tools/ref_search.py 'font page full target stretch window stale'` |

The sweep: `python3 tools/ref_search.py 'font page full target stretch window stale'` reports NOT
COVERED by all 20 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty,
bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu,
peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4), so the window-to-draw rule is this port's
own work.

### 2026-12-12 (ha) - the glyph sheet was a stale T#

`compose_source()` now asks the bound pixel program whether it samples an image at all, through
`p2_draw_samples_image()`. The sweep looks for a reference that decides a draw's texture from the
program rather than from the user-data descriptor.

| Blocker | Root cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| the whole font sheet over the page | 42 full-target draws per flip contain no `IMAGE_SAMPLE`, so SH 0x10 holds another draw's 2048x2048 font page and the port painted it over the target | the (ng) draw-rect state | **fixed (ha)**, `compose_source()` `:5052`, `p2_draw_samples_image()` `:5033` | `[page] draw #21113: ... covers 1 kind 2`; `band pixel program: sample 0 srsrc 0 ssamp 0 dmask 0`; A/B 2,066,357 non-black with bands against 2,018,645 with the title art |
| a refused draw could leave its alias | the new refusal returned before any note | the alias contract (gv) | **fixed (ha)**, `:10186` | same `g_present_alias[presented] = NULL` clear the budget-skip path makes |
| untextured fills for the refused draws | the fill path writes every pixel of the target per draw | a row fill for an untextured quad | **measured, reverted (ha)** | 15 flips in 45 s against 470-530 (`out/hf4`) |
| the attribute decode read as the fault | it is correct: one interleaved 32-byte record, UV at `+0x18` dfmt 11 nfmt 7, and window 112 decodes real per-cell UVs | none | **disproved (ha)** | `[page] band slot 1: base 0x1fa3f0018 stride 32 ... dfmt 11 nfmt 7`; window 112 `(0.717285,0.412679) (0.930763,0.237549)`, window 550 zeros |
| pixel program no image sample stale user data T# | no checkout decides a draw's source from its program's instruction list | none | `NOT COVERED` by all 20 checkouts (ha) | `python3 tools/ref_search.py 'pixel program no image sample stale user data T#'` |

### 2026-12-12 (hb) - the no-sample family paints its own quad with its own colour

`compose_try_inner()` sends a draw whose pixel program samples no image and whose descriptor is a
texture to the fill path, and paints it from its **own** vertex window (`quad_first_vertex()`) with its
own vertex colour. The head fallback is proven wrong with numbers. The sweep looks for a reference that
decides an untextured draw's coverage from its own window when its generic scissor is empty.

| Blocker | Root cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| the no-sample draws were dropped, leaving 2.3-2.6 % of the frame at the clear colour | the family is mixed: `#17940` is a full-target `(1.00,1.00,1.00,0.98)` fill, `#17941`/`#17942` are 16x33 and 17x35 sprite pieces at their own places, `#17943`/`#17944` are 0x2 and 0x0 pixel quads | the (ha) sample test, moved to the texture case | **fixed (hb)**, `compose_try_inner()` `:10186`, `quad_exec_one(..., quad_first_vertex(), nverts)` `:10229` | refusals per run: 400+ in (ha) (`out/hb2`, print cap), 318 with the gate narrowed (`out/hj1`), **0** with the own-window fill (`out/hl1`); `out/hm2` flip-0400 2,026,176 non-black / 22,227 colours and flip-0410 2,022,906 / 23,168, the same picture as the (ha) baseline |
| the head quad as the family's geometry | the head record holds another draw's `(0.00,0.00,0.00,1.00)` colour and a full-target quad, so a fill of it erases the page | none | **disproved (hb)**, reverted | four dumped frames at **0 non-black pixels** in 45 s (`out/he2`), against 2.02-2.03 M with the own window |
| a full-target fill costs the frame | the fill path issued one 4-byte copy per pixel | a row store loop | **fixed (hb)**, `p2_fill_row()` `:7059`; no repeat guard, because target + colour is not a safe key (`#17941`/`#17942` share both and cover different rects) | the (ha) per-pixel attempt ran 15 flips in 45 s (`out/hf4`); the row loop writes two pixels per store and the whole target in one call when pitch == width*4 |
| the surface copies refused as "no source" | a 1:1 surface copy (`dfmt 10`) needs no sampler, so the sample test does not apply to it | none | **fixed (hb)**, `compose_source()` gate narrowed to `dfmt 37` at `:10189` | (ha) refused `01f9bf80`/`01f88900` 400+ times per run (`out/hb2`); the (hb) run refuses none of them |
| the black wedges behind the sunburst rays | the family's own fills land in `0x01f9bf80` and the presented frame does not change, so those pixels are written by no draw this pass touched | the backdrop draw and the surface the presented flip copies | **open, measured (hb)** | `out/hm1` 2.17 % / 2.49 % and `out/hm2` 2.29 % / 2.44 % black, i.e. the same picture as the (ha) baseline; `[rowpath] draw #17979 copy` is what first paints the bottom-left corner |
| untextured draw own vertex window scissor empty GNM | no checkout decides an untextured draw's coverage from its own window with an empty generic scissor | none | `NOT COVERED` by all 20 checkouts (hb) | `python3 tools/ref_search.py 'untextured draw own vertex window scissor empty GNM'` |

The sweep: `python3 tools/ref_search.py 'untextured draw own vertex window scissor empty GNM'` reports
NOT COVERED by all 20 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty,
bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu,
peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4), so this disposition is this port's own work.

### 2026-12-12 (hc) - the blend enable is bit 30, not bit 0

`CB_BLEND0_CONTROL`'s enable bit is bit 30, from shadPS4's own Liverpool layout, and the port read bit 0
(which is `color_src_factor`'s low bit) as the enable. The sweep below is what found the layout in the
checkouts; the exact phrases are `NOT COVERED`, so the bit number comes from the struct itself.

| Blocker | Root cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| 2.28 % black wedges and cracked sprite edges | the UI draws ask for `SrcAlpha`/`OneMinusSrcAlpha` (`0x40000504`: enable, src 4, dst 5) and were drawn opaque, so the atlas's opaque black area replaced the cloud backdrop | the blend register layout | **fixed (hc)**, `p2_blend_enabled_word()` `src/runtime/modules/libgnmdriver.c:6064`, `xf_blend_enable()` `:6069`, unit test `tests/test_compose_quad.c:159` | black 2.28 % -> 0.00 % (0 pixels) at flip 0340 in two runs; the six largest baseline components (7,498/7,069/5,844/5,673/1,815/1,502 px) all 0 now; frame_compare 1,636 colours at 100.0 % lit, ratio 0.832 |
| the wedges were thought to be the no-sample family or unwritten pixels | `P2_GPU_COVER_MAP` shows every black pixel has executed geometry over it, and the last coverers are `#18072`/`#18076`/`#18053`/`#18069`/`#18029` | the coverage instrument (`:5974`, `:6086`) and `P2_GPU_SURFACE_DUMP` (`libvideoout.c:4254`) | **superseded (hc)**, (hb)'s reading | `[cover] flip 475: 52284 black pixel(s): 52284 covered ... 0 with no geometry over them`; the same black in `surface-01f88900-0340.png` |
| per-sub-quad UVs for the strip draws | the strip's own four records decode to the same 0..1 union, so the union is what the guest's attributes hold | none | **measured, reverted (hc)** | 2,021,848 non-black / 2.50 % black with sub-quads against 2,021,952 / 2.49 % without |
| the logo drawn twice and the rays over it | the draws carrying them are submitted after the logo and the port has no layer state | the next pass | **open (hc)** | the viewed frames `out/hu1/flip-0340.png`, `out/hu2/flip-0340.png` |
| CB_BLEND0_CONTROL enable bit blend control layout | `NOT COVERED` by all 20 checkouts on the exact phrases; the layout is at `third_party/refs/shadPS4/src/video_core/amdgpu/regs_color.h:44-58` and its vendored copy `third_party/refs/resogun-recomp/gpu/shadps4/video_core/amdgpu/regs_color.h:54` | none | `NOT COVERED` on the phrase (hc) | `python3 tools/ref_search.py 'separate_alpha_blend'` hits `shadPS4: src/core/devtools/widget/cmd_list.cpp:517` and `resogun-recomp: .../regs_color.h:54`; `'blend_control'` hits `shadPS4: src/video_core/amdgpu/regs.h:98`, `vulkan-ps4: src/vk_ps4_command.c:604` |

The sweep: `separate_alpha_blend` is found in shadPS4, resogun-recomp, ChonkyStation4, GPCS4, Kyty,
bbport, opengnm and orbital-qemu; `blend_control` in shadPS4, vulkan-ps4, resogun-recomp and popcap;
`NOT COVERED` for `EmuFive, OrbisGL, PopCapFramework, Ryty, fpPS4, liborbis, obliteration,
oosdk_libraries, opengnm-stack, peggle2recomp, uplift, vulkan-ps4` on the first phrase.

### 2026-12-12 (hd) - the repeat exemption is licensed on an idempotent write

A repeat of the same blit is skipped only when the write is idempotent: unblended (the source replaces
the destination), or `SrcAlpha`/`OneMinusSrcAlpha` over a fully opaque source (`src*1 + dst*0`). Neither
covers a partly transparent blended write. The sweep looks for a reference that derives a repeat or
skip rule from compositing idempotence.

| Blocker | Root cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| the composite chain ran 24 copies per flip after (hc) | the exemption keyed on the blend bit, which (hc) corrected; the property is idempotence, not the bit | none | **fixed (hd)**, `p2_write_is_idempotent()` `src/runtime/modules/libgnmdriver.c:6554`, used at `:11011` and `:7861`, unit test `tests/test_compose_quad.c:172` | `[dedupe]` 4,500 (hb) -> 0 (hc) -> **5,500** (hd); presented flips 336-344 -> 408-413, 425 for the literal shape; frame unchanged at 0.00 % black |
| the logo is drawn twice and the rays paint over it | the atlas page carries the logo cell twice and is stretched over the target with UV 0..1; the guest's per-sprite rectangle is undecoded | the (ng) per-sprite UV rectangle | **open (hd)**, measured | `[cover] rect 380,330-700,470 last covering draws: #15745 x18200 #15751 x26600`; the ghost is in the composite itself (`out/hy1/surface-01f9bf80-0340.png`, 6,498 colours in that rect) and present with the skips on and off |
| idempotent blend repeat skip copy | no checkout derives a repeat rule from compositing idempotence | none | `NOT COVERED` by all 20 checkouts (hd) | `python3 tools/ref_search.py 'idempotent blend repeat skip copy'` and `'compositing idempotent'`, both `NOT COVERED` by all 20 |

The sweep: `idempotent blend repeat skip copy` and `compositing idempotent` report NOT COVERED by
ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift and vulkan-ps4, so this predicate is this port's own work.

### 2026-12-12 (ie) - the page draws its whole atlas over the whole target

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| the logo appears twice and the rays paint over it | the guest's own page draw #17159 carries the whole 4096x4096 page at `attr 1 (0,0)-(1,1)` over the whole target at `attr 0 (0,0)-(1920,1080)` pixels; the port executes it on the sampler route and it is the page's content source | the pixel program's own descriptor and the page's height | **open (ie)**, measured; not an ordering or repeat question | `[place] #17159` `attr 0 (0,0) (1920,0) (0,1080) (1920,1080)`, `attr 1 (0,0) (1,0) (0,1) (1,1)`, `BLEND0 0x40000504`, `INFO 0x00028828`; skipping it leaves the page flat (`out/ie1`, one distinct colour) |
| per-sprite rectangles | none - the decode is right | none | **fixed (ie)**, confirmed from the guest's bytes | `[draw-state] #17196 attr 0 (799.5,1034.2)-(812.5,1053.2), attr 1 (0.9087,0.1636)-(0.9150,0.1729)`; `[uvseq]` crop `800,1034 13x19` |
| the coverage probe read a surface the next flip had written | the report ran at the next draw, against the live surface | none | **fixed (ie)**; the remaining 1,555,200/0 pattern is the instrument recording only pixel-route draws | the report takes a copy of the surface as that flip left it in the present path (`p2_gnm_cover_present`) and follows the surface word; `cov_active()` keeps the executor out of it under default env (`out/logs/ig4.log` flips 32/33) |
| page quad whole atlas uv 0 1 | no checkout reasons about a whole-source draw over a whole target | none | `NOT COVERED` by all 20 checkouts (ie) | `python3 tools/ref_search.py 'page quad whole atlas uv 0 1'` and `'full target texture stretch'`, both `NOT COVERED` by all 20 |

### 2026-12-12 (if) - the page draw samples the descriptor the guest names

The sweep looks for any reference that decides whether a whole-source draw belongs to a frame: a draw
that samples an entire texture over an entire target, when the same texture is also drawn in sub-rects
in the same frame.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| the page draw's descriptor was the last open question of (ie) | none: the program's own `IMAGE_SAMPLE` names `srsrc 1` (`s4..s7` = `SH 0x10`) and the port decodes the same words | none | **closed (if)**, measured | `[page] whole-target pixel program #17491: sample 1 srsrc 1 ssamp 3 dmask f; T# at the srsrc window 01e61380 02500000 03ffcfff 94d00fac (base resolves, 16 of 64 byte(s) non-zero), at SH 0x10 01e61380 02500000 03ffcfff 94d00fac` |
| the atlas decode was the other candidate | none: the BC3 alpha block decodes as stored | none | **closed (if)**, measured | `out/atlas-01e61380-4096x4096.rgba`: 256 distinct alpha values, alpha 0 on 33.55 %, alpha 255 on 43.37 %, pure-black RGB 33.62 % |
| the pale duplicate of the logo | not the page draw: the frame keeps it when every whole-extent `dfmt 37` stretch is refused | the per-sprite draws of the front-end composite | **open (if)**, measured | `P2_GPU_SKIP_FULLPAGE=1`: colours 185,179 -> 85,843 and the small atlas copy goes, the pale "Peggle" stays (both images viewed, `out/if5`) |
| the flip's own `fill-no-geom` draws | none: they are zero-area stems, so the guest's own vertices cover no pixel | none | **closed (if)**, measured | `[filltrace] #17496 window 442 first 0 ... rec 0 (960.0,950.0), rec 2 (960.0,952.0)`; using the window without a UV rect left the frame byte-identical, so it was reverted |
| page draw whole texture uv 0 1 stretch / full extent stretch refuse | no checkout decides whether a whole-source draw belongs to a frame | none | `NOT COVERED` by all 20 checkouts (if) | `python3 tools/ref_search.py 'page draw whole texture uv 0 1 stretch'` and `'full extent stretch refuse'`, both `NOT COVERED` by ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift and vulkan-ps4 |

The probes this pass added, both off by default: `P2_GPU_SKIP_FULLPAGE` (refuses a whole-extent
`dfmt 37` stretch and charges the write to the allowance, so an A/B runs the same draws) and
`P2_GPU_FILL_TRACE` (the vertex state of an untextured draw that wrote nothing). `ps_window_trace()`
(`src/runtime/modules/libgnmdriver.c`) replaces three duplicated print blocks with one and prints the
pixel program's own sampled window beside `SH 0x10`.

### (ig) 2026-12-12 — a composite copy with no vertex records of its own
`python3 tools/ref_search.py 'fast clear cb_color0_info bit 13'`: **NOT COVERED** by all 20 checkouts
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration,
oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift,
vulkan-ps4). `python3 tools/ref_search.py 'copy draw vertex count garbage no uv attribute'`: **NOT COVERED**
by all 20. The clear arm that *is* covered — shadPS4 `EliminateFastClear()`, `liverpool_to_vk.cpp:840`,
`amdgpu/regs_color.h:168` — was measured and closed for this guest (`CB_COLOR0_INFO` bit 13 is 0 on every
target and `CB_CLEAR_WORD0/1` are never written), so no reference decides this port's rule and it can only be
graded from a run. That is the state of B9.

### (ih) 2026-12-12 — is a repeated cell a replayed packet?
`python3 tools/ref_search.py 'duplicate packet decode twice command buffer'`: **NOT COVERED** by all 20
checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4,
uplift, vulkan-ps4) — every reference decodes a packet as it walks the buffer and none records the packet
behind a draw, so the question had to be measured in this port: `P2_GPU_DRAW_ADDR` shows 17,088 draws from
17,088 distinct packets, 0 repeats. `python3 tools/ref_search.py 'motion echo sprite draw three times per
frame'`: **NOT COVERED** by all 20, so the echo is the guest's own and grading its strength (the pixel
program's colour multiply) is port-side work with no reference to copy.

### (ii) 2026-12-12 — the V# descriptor and the pixel program's colour multiply
`python3 tools/ref_search.py 'vertex shader attribute descriptor base stride decode'`: **NOT COVERED** by all
20 checkouts; `'pixel program colour multiply destination export format'`: **NOT COVERED** by all 20. The
decode this port uses is therefore its own, and the pass pinned it with `tests/test_vsharp.c` against the
three descriptors the guest actually writes (`0x1fb9f8000` position, `0x1fb9f8010` colour, `0x1fb9f8018`
UV, all stride 32). B9's row stands: no reference decides what a draw's own colour coefficient is when the
program's multiply source is a zero user-data word.

### (ij) 2026-12-12 — the draw's vertex colour versus the pixel program's coefficient
`python3 tools/ref_search.py 'vertex colour modulation sprite fade'`: **NOT COVERED** by all 20 checkouts.
No reference decides the question this pass answered, so it was graded by an A/B on one tree
(`P2_GPU_VERT_COLOUR=0` against the default): the guest's attribute is the fade, and honouring it lifts the
lit frame from median 112 colours (5 of 8 flips lit) to 1,367 (8 of 8) against the reference's 1,361.
B9 is closed for the duplicate: the echo's strength is its own vertex colour, not a constant window.

### (ik) 2026-12-12 — the clip rectangle's address, and what trims a whole-target quad

`python3 tools/ref_search.py 'PA_SC_SCREEN_SCISSOR'`: hits in ChonkyStation4
`ChonkyStation4/GCN/RegisterOffsets.hpp:5160-5161` (`mmPA_SC_SCREEN_SCISSOR_BR/TL = 0xA00D/0xA00C`), GPCS4
`Tools/gc_9_2_1_sh_mask.h:15662`, Kyty `source/emulator/src/Graphics/Graphics.cpp:1028-1029` and
`source/emulator/include/Emulator/Graphics/Pm4.h:161,167` (`PA_SC_SCREEN_SCISSOR_TL = 0xC`, `_BR = 0xD`),
bbport `tools/re/pm4_scan_names.py:18` and `gpu/third_party/gcn/include/gcn/si_ci_vi_merged_offset.h:5189`,
fpPS4 `tools/gfx6_chip/si_ci_vi_merged_offset.h:5189-5190`, opengnm `src/drawcommandbuffer.c:801` and
`include/pm4/amdgfxregs.h:3605` (`R_028030`), orbital-qemu `hw/ps4/liverpool/gca/gfx_7_2_d.h:1037-1038`,
shadPS4 `src/core/devtools/gcn/gcn_context_regs.cpp:248`; **NOT COVERED** by EmuFive, OrbisGL,
PopCapFramework, Ryty, liborbis, obliteration, oosdk_libraries, opengnm-stack, peggle2recomp,
resogun-recomp, uplift, vulkan-ps4. The generic pair (0x090/0x091) and the viewport pair (0x094/0x095) are
named by Kyty `Pm4.h:268-269,282`, ChonkyStation4 `:5088-5089`, orbital-qemu `:1035-1036,1042` and opengnm
`amdgfxregs.h:3930,3949`. `python3 tools/ref_search.py 'PA_SC_SCREEN_SCISSOR_TL context register'` and
`'scissor rectangle clip sprite windows offset'`: **NOT COVERED** by all 20 checkouts - no reference decides
what trims a whole-target quad whose UV rect is a crop, which is why (ik) leaves that as the next
measurement.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| the port clipped by registers the guest never writes | `PA_SC_GENERIC_SCISSOR` read at 0x190/0x191 and `PA_SC_SCREEN_SCISSOR` at 0x00/0x01; the map puts them at 0x090/0x091 and 0x00C/0x00D | none | **fixed (ik)**, `p2_clip_fold()` `libgnmdriver.c:9573`, `p2_draw_clip()` `:9613`, callers `:7945` and `:9615` | `[place] draw #15560 ... screen scissor 0x00000000 0x04380780`; `tests/test_clip_rect.c`, ctest `clip_rect`; no pixel change, as the guest's rect is the whole surface |
| the pale duplicate logo, the ray bands and the over-large title | five texture draws per flip cover the whole target with a **cropped** UV rect and magnify one cell of the 4096 page up to 6x (`#11995 uv (0.4890,0.5926)-(0.5680,0.6546)` = 324x254 texels over 1920x1080); the guest writes no scissor for them and the vertex program's only constant is the projection | the draw's real rectangle | **open, measured (ik)**; a probe that skipped the class removed the logo entirely, so the class is the title's content source | `P2_GPU_RECT_TRACE=400,100,1900,700 P2_GPU_RECT_DFMT=37 P2_GPU_RECT_TRACE_FROM=3000`; A/B `out/ikA` (title) against `out/ikB` (clouds, black holes, no letterform) |

### (il) The capture window, and the page draw measured through the guest's own program

Regexes swept with `python3 tools/ref_search.py` and recorded as **NOT COVERED** by all 20 checkouts
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration,
oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift,
vulkan-ps4): `'swapchain present cleared buffer double buffer flip'` and
`'atlas page blit whole target sprite rect uniform scale'`. Neither the presentation window nor the
page-class mapping is decided by any reference in the tree; both are decided by the port's own
measurements, which is why the window fix below is verified by the files a run writes and not by a source.

`P2_GPU_VS_AT=<draw>[-<draw>]` (`libgnmdriver.c:10561`) runs the guest's vertex program over the guest's
own resource descriptors and prints its exports next to the port's fixed attribute fetch. Over draws
19660-19740 every draw prints `mask 2` (parameter 0 exported, **no POS0**) and slot 0 vertex 0 reads
`(0,0,0,1)` from record `0x6001fb9f8000`. That is the guest's own full-target page quad, so the page draw's
target rect is faithful and (ik)'s attribution of the pale art to that class's mapping is superseded.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| a capture mixes two guest phases | `P2_FLIP_EVERY`'s `flip-NNNN.png` dump ignored `P2_FRAME_AFTER` while `dump_frame()` honoured it; both write into one directory | none | **fixed (il)**, `libvideoout.c:4233` | `P2_FLIP_EVERY=50 P2_FRAME_AFTER=350` writes `flip-0350.png` and `flip-0400.png` only (`out/il10`, exit 0); before the fix it wrote flips 0008-0400 |
| "most dumped flips are cleared buffers" | not a port defect: the mixed window above averaged the guest's black loading stretch over the title; every dumped flip from 350 on carries 2,073,600 non-black pixels | the window fix | **retracted (il)**, measured | `out/il8`: 10 of 10 frames from flips 600-650 at 100.0 % lit, 44,250-52,060 colours, median 1,742 against the reference's 1,361 |
| the whole-target cropped-UV class is "the logo magnified 6x" | wrong: that class is the backdrop. Alone (`P2_GPU_ONLY_BAND=1`) it paints nothing, and suppressing it (`P2_GPU_SKIP_FULLPAGE=1`) blacks out every dumped flip | none | **superseded (il)** | `out/il5-skip`, `out/il7`: 1 colour, 0 non-black; `[rect]` shows tint `0,0,0,0` for the class |
| the pale oversized echo glyphs and the skewed PLAY pill | a quad the guest submits and the port maps faithfully (slot 0 is the guest's own V# base); the open question is which record window those draws select | the draw's own record window | **open, measured (il)** | `out/il8/frame-0005.png` (flip 620) against `out/ref-reference/frames`; `P2_GPU_VS_AT=19660-19740` |

### (im) A rejected vertex window, and the head scaffold as a copy's geometry

Sweeps (`python3 tools/ref_search.py`), both **NOT COVERED** by all 20 checkouts (ChonkyStation4, EmuFive,
GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries,
opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4):
`'VGT_INDX_OFFSET first vertex auto index draw'` and
`'head scaffold vertex buffer record 0 full screen quad'`. The base-vertex rule the port follows is cited
from shadPS4 `src/video_core/renderer_vulkan/vk_rasterizer.cpp:151` at `libgnmdriver.c:6806`; what a
*rejected* window means is not described anywhere, so it is measured here.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| the atlas page painted over the whole frame every flip | `quad_draw_first()` answered record 0 (the shared scaffold: full-target positions, UV `0..1`) whenever a draw's own window had no readable UV rect; over a 4096 atlas that is the whole page. `#19579` (`VGT_INDX_OFFSET 0x4`) took that path, and its 8.3 MB write was the last in the flip | the surface a draw samples | **fixed (im)**, `libgnmdriver.c:6842`, helper `xf_present_paints()` `:4705` | same-flip A/B: `out/im6-old` (`P2_GPU_HEAD_ANY=1`) 230,400/230,400 samples non-black at 55,295-56,465 colours against `out/im6-fix` 222,023-222,623 at 79,839-81,030; the flat wash and the black wedge are gone |
| the pale oversized wordmark, the ray wedges and the 1.6x title | not this draw: with the sheet gone the frame is the guest's own composite, and the wordmark is still ~1.6x the reference and cut off, with ray wedges across it | the draw that paints the 1.6x wordmark | **open, measured (im)** | `out/im6-fix/frame-0002.png` against `out/ref-reference/frames/frame-0039.png`; per-draw texel-to-pixel ratio from the `[place]` lines (1.2-1.6x group beside the 206 draws at 1.0x) |
| the sheared PLAY pill | still present after the sheet is gone; the pill draws at a skewed quad | the same draw's window | **open, measured (im)** | `out/im6-fix/frame-0002.png` (bottom centre) against the reference's rounded pill |

### (io) The record the non-paint readers decode, and the per-draw SH writes

Sweeps: `'triangle strip vertex order rotated quad uv interpolation'` and
`'title screen animation settle scale UI 1280x720 to 1920x1080'` - **NOT COVERED** by all 20 checkouts
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration,
oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift,
vulkan-ps4). The primitive-type mapping *is* covered: `opengnm/include/pm4/amdgfxregs.h:5334-5349` gives
`DI_PT_TRILIST = 4`, `DI_PT_TRISTRIP = 6`, `DI_PT_RECTLIST = 17`, and `opengnm/include/gnm_types.h:415-426`
gives the same GNM enum. `VGT_PRIMITIVE_TYPE` is uconfig 0x242 (`libgnmdriver.c:8424`).

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| every non-paint reader described record 0 instead of the draw's own record | `quad_prepare()` passed `0u` to `quad_prepare_from()`, so `[place]`/`[vsbad]`/the census decoded the shared scaffold (full-target box, UV `0..1`, colour `(0,0,0,0)`) for every draw | `quad_draw_first()` | **fixed (io)**, `libgnmdriver.c:6605` | `out/logs/io3.log` reports three distinct quads/UVs for draws 19500-19502 where `out/logs/im1.log` reported the scaffold three times; build warning-clean, ctest 26/26, guest run exit 0, 0 fault lines |
| is there a per-draw placement transform in the SH user data? | none: the title's draws make **zero** SH writes (`P2_SH_AT=19495-19515`), the run's only SH opcode is `IT_SET_SH_REG` (19,189 packets), and no `IT_SET_SH_REG_OFFSET`/`_INDEX`/`IT_LOAD_SH_REG` appears | none | **measured, closed (io)** | `out/logs/io2.log`: 0 `SET_SH_REG` lines in the window; opcode census of 35,482 draws |
| the ~1.6x, diagonal, overlapping glyphs and the sheared PLAY pill | still open: the paint path already used the draw's own window, so this fix names the evidence, not the geometry | the draw's own `[vsharp]` records vs its neighbours | **open (io)** | `out/im6-fix/frame-0002.png` against `out/ref-reference/frames/frame-0039.png` |

### (ip) the vertex-colour column, and the tint fallback as the next blocker

Sweep `python3 tools/ref_search.py 'vertex colour attribute tint fallback shader constant multiply alpha'`:
**NOT COVERED** by all 20 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty,
bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu,
peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4). No reference decides how a guest that declares
a black-transparent vertex colour and a white program constant should be composited, so the question is
measured in the port.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| the `[place]` colour column read as guest data for four passes | `quad_prepare_from()` (`libgnmdriver.c:6451`) never fills `q->c`; only `quad_attributes_from()` (`:6636`) does, and `[place]` does not call it, so the printed `0.000 0.000 0.000 0.000` is a zeroed field | the trace calling `quad_attributes_from()` | **explained, open to fix (ip)** | `out/logs/io3.log` prints the same zeroed tint before and after `quad_prepare()` changed; the paint's `[quad]` line prints `1 1 1 1` for the same draws |
| the echo draws may be painted opaque | `p2_vertex_colour_wins()` (`:7370`) plus the substitution at `:7785` decide between the draw's colour and the program's constant; the draw's colour has never been printed | a real colour column | **open (ip)** | requires the trace fix above, then one guest run |

### (iq) the vertex-colour column, measured at last

Sweep: the `tools/ref_search.py 'vertex colour attribute tint fallback shader constant multiply alpha'` search
recorded in (ip) is the one that governs this question; it is **NOT COVERED** by all 20 checkouts, so no
reference decides the value and the port measures it from the guest's own record.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| the `[place]` tint column was an empty field, not guest data | the trace printed `qq.c[0]` and `quad_prepare_from()` (`libgnmdriver.c:6451`) fills only positions and UVs | none | **guest-verified fixed (iq)** | `out/logs/iq1.log`: every line now ends `(draw's record)`; draws 14364/14365 print `1.000 1.000 1.000 1.000` and `1.000 1.000 1.000 0.353` for one shared quad and UV |
| the pale duplicate wordmark read as an alpha error | the echo pair declares alpha **0.353** in its own record, and `p2_vertex_colour_wins()` (`:7370`) accepts it, so the paint composites it faint as the console does | none | **rejected (iq)** | `out/logs/iq1.log` draws 14364/14365 |
| the wordmark still stands ~1.6x the reference's scale with diagonal overlapping copies, ray wedges and a sheared pill | not yet attributed: the colour, primitive, viewport, blend, index-window and shared-record candidates are each measured and excluded, so the remaining site is the draw's quad-to-texel scale itself | a pixel-level comparison of an echo pair against the reference | **open (iq)** | `out/im6-fix/frame-0002.png` against `out/ref-reference/frames/frame-0039.png`; ratio 1.28 on median colours |

### (is) the image descriptor and the half-scale measurement

Sweep `python3 tools/ref_search.py 'image resource descriptor width height tiling_index pitch'`:
**NOT COVERED** by all 20 checkouts, so this sweep settles nothing by itself. The field positions used come from the
port's own documented decode of `third_party/refs/shadPS4/src/video_core/amdgpu/resource.h` (`struct Image`, recorded in
(ii)), read from that header directly: `xf_image_decode()` (`libgnmdriver.c:3626`) reads the same bits for base, data
format, num format, width-1, height-1 and the tiling index.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| the front end composites at half its texel scale, read as a port defect | none: the paint samples at `u * aw` with `aw` the page's own decoded width, and the guest declares quads at 0.501 x 0.500 of their texel spans | none | **rejected (is)** | `libgnmdriver.c:6957-6971`, `:7919-7920`, `:7950-7951`; 262 draws of `out/logs/iq1.log` |
| the wordmark differs from the reference in position and composition | not yet attributed; size and sampling are now excluded, so the remaining site is where a quad's positions land | the reference wordmark's bounding box in pixel units | **open (is)** | `out/im6-fix/frame-0002.png` against `out/ref-reference/frames/frame-0039.png`; ratio 1.28 |

### (it) the comparison grid, and the wordmark box

Sweep `python3 tools/ref_search.py 'capture resolution rescale downscale frame compare'`:
**NOT COVERED** by all 20 checkouts - no reference checkout owns a capture-comparison tool, so the grid rule is the
port's own and is unit-visible in `tools/frame_compare.py`.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| the port looked 1.6x too large against the reference | the comparison sampled a 1920x1080 capture and a 1280x720 capture at their own sizes; colour count tracks pixel count, not the picture | none | **fixed (it)** | same PNG sets: before 2,248 vs 1,361 (ratio 0.605), after 2,082 vs 1,361 (ratio 0.654) |
| the entries since (iq) quoted 1,742 colours at 100.0 % lit | a wrong figure was copied forward | none | **corrected (it)** | `tools/frame_compare.py out/im6-fix` reads 2,248 at 96.5 % |
| the 1.280 il8 ratio quoted since (il) | a 1080p port capture scored against a 720p reference on two grids | none | **fixed (it)** | il8 on one grid: median 1196 vs 1361 = port/reference 1.138; best 1662 vs 1449 = 1.147 |
| the wordmark's rendered box against draw #14364's declared rect | not measured: the warm-bright mask spans the whole frame on both captures | a mask that isolates the wordmark | **open (it)** | `(0,1279,0,719)` for both sides at 720p |

### (iu) the position path, measured

Sweep `python3 tools/ref_search.py 'vertex position clip space transformed quad corners'`: **NOT COVERED** by all 20
checkouts - the question is not one a reference emulator's source answers, because this port has no clip/NDC stage for
a guest vertex to be transformed into.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| the port adds a transform of its own to guest quad positions | none: the rasteriser reads the fetched corners unchanged | none | **rejected, proven (iv)** | `out/logs/iu3.log`: draw #15088 fetched (501.0804,292.9300)-(1428.5366,1012.9288), emitted the same, `factor x 1.000000 y 1.000000`; chain at `libgnmdriver.c:2900`, `:2940`, `:6451`, `:8424`, `:8520` |
| the wordmark's reference box | the gold mask returns a component far smaller than the declared rect on both sides (279x111 reference, 319x313 port) | a mask that isolates the wordmark | **open (iu)** | `frame-0039` bbox `x 496..775 y 201..312`; port bbox `x 493..812 y 288..601` |
| the duplicated bright copy, the ray wedges, the pill's shear | not the position path (proven 1.0); still unattributed | the flat-colour rect diff named as the next measurement | **open (iu)** | `out/im6-fix/frame-0002.png` against `out/ref-reference/frames/frame-0039.png`; ratio 0.654 |

### (iv) the corner instrument

Sweep `python3 tools/ref_search.py 'vertex buffer record decode float position'`: **NOT COVERED** by all 20 checkouts.
The record is a GCN vertex buffer, and the port reads it through its own `p2_vsharp_decode()` (`libgnmdriver.c:2900`)
pinned by `tests/test_vsharp.c`; `opengnm/include/gnm_types.h` names the format table but says nothing about this
draw's record.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| the (iu) instrument's `factor` was x/x and printed 1.0 always | `ax / q.x[ia]` divides one read of the array by the same read | none | **fixed (iv)** | `libgnmdriver.c` `P2_GPU_GEOM` block now prints `emitted minus record`; `out/logs/iv1.log`: `dx 0.000000 dy 0.000000` for draws #14937/#14938 |
| the port adds a transform of its own to guest quad positions | none: the emitted corner equals the record's own decoded corner to six decimals | none | **rejected, proven (iv)** | `out/logs/iv1.log`; chain `:2900`, `:2940`, `:6451`, `:8424`, `:8544` |

### (iw) duplicate paint and the wordmark box

Sweep `python3 tools/ref_search.py 'draw batching duplicate submission present twice'`: **NOT COVERED** by all 20
checkouts; whether this guest's draw list repeats is a property of the guest's own command buffer, read from the log.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| one draw is submitted or executed twice | none: 9,222 distinct draws, one paint each; the multiple `[place]` lines are the trace's own blocks | none | **rejected (iw)** | `out/logs/iu3.log:8546-8560`; counts in the BOOTLOG entry |
| the wordmark box | measured by column/row projection of a gold mask, not by largest component | none | **measured (iw)** | reference `x 479..924 W 445, y 163..516 H 353`; port `x 502..1107 W 605, y 209..559 H 350`; declared `x 334..952 W 618, y 195..675 H 480` |
| gold ink 155 px right of the wordmark quad's right edge (x 1107 against 952) | an unidentified draw puts it there; the wordmark's own quad and UV window are excluded by the numbers above | a list of draws overlapping x 1428..1661 guest px | **open (iw)** | the three boxes above, all at 1280x720 |

### (ix) the overhang draws

Sweep `python3 tools/ref_search.py 'sprite batch repeated uv atlas cell multiple positions'`: **NOT COVERED** by all 20
checkouts; whether the guest repeats a sprite is its own command-buffer content.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| the pale echo is the overhang | no: #15089 has the same rect and the same UV as #15088; only alpha 0.353 differs | none | **rejected (ix)** | `out/logs/iu3.log`, wordmark pair lines |
| the gold sprite at UV `(0.9395,0.4797)-(0.9927,0.5635)` drawn three times | three draws at (1401,221), (1442,105), (1487,282); same for two other UV windows | a flip number on the trace | **open (ix)** | the enumeration table in the BOOTLOG entry |
| the reference gold box may be clipped by the 25 % threshold | reference gold ends at x 924 against the quad edge 952 | a threshold sweep | **open (ix)** | (iw) projection box |

### (iy) the overhang retired, and the wedges

Sweep `python3 tools/ref_search.py 'triangle list per-triangle uv half quad interpolation'`: **NOT COVERED** by all 20
checkouts; the port's own per-triangle UV bookkeeping has no upstream owner.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| 155 px of gold ink right of the wordmark quad | the measurement came from the stale `out/im6-fix` capture; the current flip's gold ends at x 857 and no draw covers x > 1428 | none | **retired (iy)** | gold projections at two thresholds in the BOOTLOG entry; `out/logs/iy1.log` flip 396 grouping |
| the same sprite at three positions is a duplicate | it is animation across flips: one flip has zero draws in the overhang box | none | **rejected (iy)** | 27 traced draws of flip 396 |
| straight diagonal seams cut the letters, sunburst and pill | not yet attributed; the two triangles of a six-record list must each carry their own half of the UV rect | per-triangle UV print | **open (iy)** | `out/iy1/frame-0000.png` by eye |

### (iz) the reversed scanline denominator, and the background wedges

Sweep `python3 tools/ref_search.py 'scanline span crossing reversed denominator triangle'`: **NOT COVERED** by all 20
checkouts; no reference project owns this port's software rasteriser, so the crossing arithmetic has no upstream owner.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| straight diagonal seam cutting the letters, sunburst and pill | the scanline crossing used `(py - py0) / (py0 - py1)`, mirroring the crossing about `px0`; a quad's second triangle got a 3 px row span and kept 2,157 of ~333,000 pixels (`libgnmdriver.c:8624`) | none | **guest-verified fixed (iz)** | `[wrote]` 2,157 -> 334,348 on draw #14469 of `out/logs/iz9.log`; diagonal band edges >60: 12 -> 111 (reference 107); `out/iz-fix4/flip-0630.png` by eye |
| PLAY pill ends in a point | same cause: the pill quad's second triangle kept a strip, so the pill's right cap was never painted | the row above | **guest-verified fixed (iz)** | rightmost pill-blue per row: 18 rows to x 1139 -> 52 rows to x 1156 (reference ~51 rows to ~1155) |
| per-triangle UVs of a six-record quad carry the whole UV rect | rejected: each triangle prints its own half (`libgnmdriver.c:8522`) | none | **rejected (iz)** | `[tri]` pairs in `out/logs/iz3.log` |
| faint straight wedges in the background | not yet attributed; the same layer is drawn by a quad whose triangles now each keep their half, so the remaining wedge has a different cause | background draw named by `[place]` | **open (iz)** | `out/iz-fix4/flip-0630.png` by eye |

### (ja) the P2_QUAD_MAX cap on triangle-list fans

Sweep `python3 tools/ref_search.py 'triangle list vertex cap quad max long fan background wedge'`: **NOT COVERED**
by all 20 checkouts; no reference project implements this port's quad path with a hard vertex cap, because hardware
rasterisers do not truncate primitive lists.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| faint straight wedges in the title background | `P2_QUAD_MAX=6` truncated triangle lists (`prim=4`) with 9/12/15/18 records (fan from vertex 0, apex repeated every triple) after the first two triangles; the rest of the fan was never painted | none | **guest-verified fixed (ja)** | wedge metric theta 15 rho 420: iz630 22.67 -> ja-fix6 2.50 (reference 3.17); frame diff port median 1,551 colours at 99.8 % lit vs reference 1,361 at 100.0 %, colour ratio 0.877; `out/ja-fix6/flip-0560.png` beside `out/iz-fix4/flip-0630.png` and `out/ref-reference/frames/frame-0039.png` |

### (jb) degenerate fills, the three-glyph label, and the corner gap

Sweep `python3 tools/ref_search.py 'render target clear colour CB_COLOR0_CLEAR_WORD'`: **NOT COVERED** by all
20 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4,
uplift, vulkan-ps4) for that phrasing, so it was retried as `python3 tools/ref_search.py 'clear_word0'`, which
hits `bbport/gpu/render/gcn_to_vk.cpp:627`, `bbport/gpu/render/gcn_to_vk.h:64`,
`shadPS4/src/core/devtools/widget/reg_popup.cpp:57`, `shadPS4/src/core/devtools/gcn/gcn_context_regs.cpp:54`,
`shadPS4/src/video_core/amdgpu/regs_color.h:204`,
`resogun-recomp/gpu/shadps4/video_core/renderer_vulkan/liverpool_to_vk.cpp:842`,
`resogun-recomp/gpu/shadps4/video_core/amdgpu/regs_color.h:196`, `opengnm/include/gnm_rendertarget.h:137`,
`opengnm/docs/reference/rendertarget.md:95`, `Kyty/source/emulator/src/Graphics/GraphicsRun.cpp:2022`,
`Kyty/source/emulator/src/Graphics/Graphics.cpp:1015`, `ChonkyStation4/GCN/RegisterOffsets.hpp:434`,
`GPCS4/Tools/gc_9_2_1_sh_mask.h:19453`, `fpPS4/tools/gfx6_chip/si_ci_vi_merged_offset.h:463`,
`orbital-qemu/hw/ps4/liverpool/gca/gfx_7_2_d.h:120`; the `clear_word0` sweep is **NOT COVERED** by EmuFive,
OrbisGL, PopCapFramework, Ryty, liborbis, obliteration, oosdk_libraries, opengnm-stack, peggle2recomp,
uplift, vulkan-ps4.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| 23 untextured fills per title flip write no pixel | the guest's own six records collapse to a 0-width or 0-area quad (`(960,950)-(960,952)`, all-zero windows); the paint's `fabsf(area) < 1e-6` test refuses them as the records say | none | **rejected as a defect (jb)** | `out/logs/jb8.log` `[filltrace]`, matrix and position V# both resolving |
| the pill's label reads "LAY" because the port drops the P | the guest submits twelve label draws at three x positions only, four passes each; no fourth position exists in its stream | the label's source is upstream of the composition | **open (jb)**, not a composition drop | `out/logs/jb7.log` `[census]` #24579..#24590 |
| 0.44 % of the presented frame is pure black, in two left-edge corner triangles | the two corners lie outside every background triangle (background reaches `x 0` only at `y 215..989`); the console covers them, and the mechanism is the guest's clear colour or a differently placed background quad | `CB_COLOR0_CLEAR_WORD0/1` read, or the background quad's placement | **fixed (jc)** | clear words are zero (`out/logs/ctxregs.log`); the layers' own placement paints them: black 0.44 % -> 0.00 % in 10 of 10 frames, ratio 0.836 -> 0.919 (`out/jb1` vs `out/jc12`) |
| 16 full-target blends of one source into one target per flip (**fixed (jj)**): fused into one row pass | the guest composites the same 8.1 MB picture into an accumulation surface 15 times shaded plus once unblended, then copies it to the presented buffer; each blend must composite over its own result, so none can be skipped | a fused deferred group (not yet written) | **open (ji)**, measured | `[copy] flip 20` in `out/logs/ji3.log`; a scan cache was tried and reverted (composition 23.6 -> 8.7 ms, one frame lost 0.00 % black) |
| a presenting flip costs 27.1 ms and 57 flips/s allows 17.5 ms | composition is 23.6 ms of it: 4,426 full-target row writes of 7.9 MB in 20 s (35 GB at ~4.5 GB/s), ~13 per flip, and the 3,904 repeats are alpha blends whose second write is not idempotent, so none can be skipped | deferred composition or chain collapsing | **open (jh)**, measured; repeat skip landed and skips 0 here | `[cost] flip` means in `out/logs/jh5.log`; `[compose-stats]` in `out/logs/jh4.log` |
| a blended page draw costs 115-124 ms and does not enter the full-target branch | `P2_GPU_ROW_GATE=1` prints no line for them, while every full-target textured draw reads `full 1 const 1 same 1 unit 1`; so they are the per-pixel loop's non-full-target case, not a tint gate | their own geometry, printed at the draw that costs > 10 ms | **open (jg)**, cause narrowed, last hypothesis disproved | `out/logs/jg2.log` `[rowgate]`; `out/logs/jg4.log` for the reverted candidate |
| a blended full-target page draw costs 115-124 ms | it is a constant-tint fade (tint not 1.0), and the full-target row path accepts only a unit tint (`libgnmdriver.c:8181`) while its blend formula ignores the tint (`:7690`), so it falls into the per-pixel barycentric loop at 56 ns/pixel | the row blend formula | **open (jf)**, measured, next change | `[dcost]` rows for #130/#210/#290 in `out/logs/jf1.log`; `[copy] slow: per-quad ... blend 1 ... 2,074,080 pixel(s)` in `out/logs/jd5.log` |
| the loading-phase flip rate is 23-26/s against the probe's recorded 56.8-59.4 band, and a composed flip cannot reach it | the band was recorded on a run whose frame was one black colour on all 2,073,600 pixels (`docs/BOOTLOG.md:338`), i.e. no composition; a composed flip paints ~20 full-target passes, 166 MB at ~5.3 GB/s on one core = 31-37 ms (`out/logs/je3.log`), where 57 flips/s allows 8 ms | composing off the guest's thread, or not recomposing unchanged layers | **open (je)**, cause measured; band unchanged, not lowered | `[cost] flip 14/15` in `out/logs/je3.log`; 8.3 MB copies at 2.0-4.7 ms in `out/logs/je1.log` |
| the loading-phase flip rate is 23.7/s against the probe's recorded 56.8-59.4 band | the band was recorded when the loading phase did 1,432 buffers and 51,550 draws in 20 s; every build since (ja) does 145-190 buffers and 2,800-4,600 draws because the background is painted rather than skipped. The newest pre-fix commit measures 24.3/s, so the band is stale, not a regression | re-recording the probe's band and `--min-flips`, then the composition cost (33 ms/flip, per-quad) | **open (jd)**, measured on both binaries | 3 runs each: (jd) 26.1/23.7/22.8, `d7acd05` 23.5/25.0/24.3; `out/logs/jd5.log` `[copy] slow: per-quad draw #210 ... 117 ms` |
| the title's left corner bands are black again if the layer keeps its own window | the draws that paint the corners take the **old** head clause (they copy a surface the frame reads), so the margin path never matches at the title: 0.32-0.80 % black, `P2_GPU_MARGIN_TRACE=1` silent | none while the (jc) placement is the default | **rejected (jd)**; the (jc) replacement is kept | `out/jd6` six frames at 0.32-0.80 % black; `out/jd9` six frames at 0.00 % with the default |

## (jj) the fused full-target blend group

Sweep `python3 tools/ref_search.py 'fuse consecutive identical full-target blend one row pass'`: **NOT
COVERED** by all 20 checkouts - a GPU blends in hardware and has no two software draws of one surface to
fuse. Measured (`out/logs/jj1.log`): `[fuse] draw 49: 16 identical full-target blend(s) applied in one row
pass`, `[fusecheck] 16 repetition(s), sampled rows: 0 differing byte(s)`. Composition 23.6 -> 6.6-9.9 ms,
36.9 -> 47.7-56.4 flips/s, 10 of 10 frames at 0.00 % black (`out/jj6`).

## (ji) the 16 copies per flip and the row-scan cache

Sweep `python3 tools/ref_search.py 'blend row alpha opaque scan cache tile'`: **NOT COVERED** by all 20
checkouts - a GPU decodes blend state in hardware and re-reads its own framebuffer, so there is no per-row
alpha scan to cache. Measured (`out/logs/ji3.log`, flip 20): `01f9bf80 -> 01f88900 row-tex 1x` with blend 0,
then `01f9bf80 -> 01f88900 row-tex 15x` with blend 1, all at rect `0,0-1920,1080`, then
`01f88900 -> 01fb1600 row-tex 1x` into the presented buffer. A per-source scan cache cut composition from
23.6 ms to 8.7 ms (36.9 -> 45.8/47.7/47.8/56.6 flips/s) and was reverted: one frame in 10 read 0.01 % black.

## (jh) the repeat skip and the real flip-rate baseline

Sweep `python3 tools/ref_search.py 'copy pair generation redundancy skip unchanged surface'`: **NOT
COVERED** by all 20 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport,
fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
resogun-recomp, shadPS4, uplift, vulkan-ps4): a GPU has no software copy chain to deduplicate.

Quiet-host measurement, six 20 s runs in one session: this build 38.1/37.9/34.4 flips/s, the reverted build
39.6/38.4/37.3. Every earlier pair in (jf)/(jg) was measured while another guest run of the same pass was
running, which drops the rate to 10.7-17.2. `P2_GPU_FLIP_COST=2` (`out/logs/jh5.log`): 327 flips, mean
interval 27.1 ms, composition 23.6 ms. `P2_GPU_COMPOSE_STATS=1` (`out/logs/jh4.log`): 4,426 full-target row
writes of 7.9 MB in 20 s, 3,904 repeats, 0 skippable (they are alpha blends, not idempotent).

## (jg) the row-path tint generalisation, measured and reverted

Sweep `python3 tools/ref_search.py 'row path constant tint blend alpha row-copy'`: **NOT COVERED** by all
20 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4,
uplift, vulkan-ps4): a GPU has no row path to generalise, so there is nothing to copy and the port's own
measurement decides.

Measured: the candidate read 18.6 / 10.7 / 16.8 flips/s against 23-26, and `out/logs/jg4.log` presented
54 % black frames in 6 of 10 plus one SIGSEGV; `P2_GPU_ROW_GATE=1` (`out/logs/jg2.log`) shows every
full-target textured draw is already `full 1 const 1 same 1 unit 1`, and the 115-124 ms draws have no line
at all - they never enter that branch.

## (jf) a composed flip's cost, attributed draw by draw

Sweep `python3 tools/ref_search.py 'blend source alpha tint constant multiply row'`: **NOT COVERED** by all
20 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4,
uplift, vulkan-ps4): a GPU applies the tint in its shader, so no reference carries a row-path
specialisation for a constant tint to copy.

Measured with `P2_GPU_DRAW_COST=1` (`out/logs/jf1.log`): 2,506 draws, 2,644 ms; four draws \u2265 10 ms
(#290 123.9, #130 118.7, #210 115.1, #1034 12.9 ms), each a blended full-target same-size page draw at
56 ns/pixel; `P2_GPU_FLIP_COST=2` (`out/logs/jf3.log`) prints 44 flips per 20 s run, mean interval 52.8 ms
with mean composition 45.1 ms.

## (je) the flip-rate band measured a frame with no composition

Sweep `python3 tools/ref_search.py 'async present queue frame pacing gpu thread'`: **NOT COVERED** by all 20
checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4,
uplift, vulkan-ps4). Retried as `python3 tools/ref_search.py 'dirty rect recompose only changed layers'`:
**NOT COVERED** by the same 20. Every reference presents through a GPU, where the per-flip cost this entry
measures (31-37 ms of software composition, `out/logs/je3.log`) does not exist, so there is no code to copy.

Where the band came from, with file:line: `docs/BOOTLOG.md:334` "**59.4 / 59.3 flips/s**" in the same entry
that says at `:338` "Composition, measured from the dumped presented buffers: **1 distinct colour
`0x00000000` on all 2,073,600 pixels, 0 non-black** - the flip path presents, nothing draws into the
buffer"; and `docs/BOOTLOG.md:1568` "**59.4 flips/s**, 1,432 command buffers, 478,123 packets, 51,550
draws". `scripts/headless_probe.sh:118` reads the same counter (`flips: [0-9.]+/s`) from the same plain
20 s run, so the two numbers are comparable: the old one had no pixel work.

## (jd) the corner fix's cost: none measurable, and a stale probe band

Sweep `python3 tools/ref_search.py 'full target layer margin strip scissors clamp'`: **NOT COVERED** by all
20 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4,
uplift, vulkan-ps4). Retried as `python3 tools/ref_search.py 'scissor rect per draw render pass tile'`:
**NOT COVERED** by the same 20. A rasteriser clips with a scissor rectangle in hardware, so no reference
implements a margin repaint; the mechanism is the port's own and is off by default
(`P2_GPU_HEAD_MARGIN=1`, `docs/ENVIRONMENT.md`).

Flip-rate comparison, three 20 s runs of each binary on a quiet machine (the same `flips: X/s` line the
probe reads): this build 26.1 / 23.7 / 22.8 (median 23.7); `d7acd05` in `/tmp/sym-jb` 23.5 / 25.0 / 24.3
(median 24.3). The probe's built-in 56.8-59.4 band was recorded on a loading phase that did 1,432 command
buffers and 51,550 draws in 20 s; every build since (ja) does 145-190 buffers and 2,800-4,600 draws.

## (jc) the title's left corners: the layer's own placement, not a clear

Sweep `python3 tools/ref_search.py 'VGT_INDX_OFFSET firstVertex window quad placement'`: **NOT COVERED** by all
20 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4,
uplift, vulkan-ps4). Retried as `python3 tools/ref_search.py 'quad window UV rect unreadable fallback scaffold'`,
which is **NOT COVERED** by the same 20: a hardware rasteriser has no unreadable-UV fallback, so no reference
implements one. The placement rule is therefore derived from the port's own measurement and recorded in
`docs/BOOTLOG.md` (jc), not copied.

The `clear_word0` sweep of (jb) stays the only reference material for the rejected clear-word hypothesis:
`bbport/gpu/render/gcn_to_vk.cpp:627`, `bbport/gpu/render/gcn_to_vk.h:64`,
`shadPS4/src/core/devtools/gcn/gcn_context_regs.cpp:54`, `shadPS4/src/video_core/amdgpu/regs_color.h:204`,
`resogun-recomp/gpu/shadps4/video_core/renderer_vulkan/liverpool_to_vk.cpp:842`,
`opengnm/include/gnm_rendertarget.h:137`, `Kyty/source/emulator/src/Graphics/GraphicsRun.cpp:2022`,
`ChonkyStation4/GCN/RegisterOffsets.hpp:434`. (jc) read those registers in the running guest and they are
zero at every presented-chain draw, so bbport's packing has nothing to apply.

## (kk) the guest stops reading the pad on the front-end screen

Sweep `python3 tools/ref_search.py 'pad read stops when the front end screen appears'`: **NOT COVERED** by
all 20 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4,
liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
resogun-recomp, shadPS4, uplift, vulkan-ps4). The finding needs no reference: on hardware the guest's own
loop decides when `scePadReadState` is called, so a host-side rule about a guest that stops polling does
not exist in any checkout. What the checkouts do cover is the read itself, and that is why the sweep is
recorded rather than skipped: `shadPS4/src/core/libraries/pad/pad.cpp` (the read and the
`OrbisPadData` layout), `Kyty/source/emulator/src/Libs/Pad/PadLib.cpp` and
`fpPS4/ps4libdoc.pas` (the NIDs). The mapping the guest applies afterwards (Cross to key 7 only while
its input manager's `+0x2c0` byte is non-zero, Circle to key 7 otherwise) is this title's own code at
`0x405efdcf`, read with `tools/disasm_range.py`, and no reference implements it.

The earlier input sweeps stay in force: (zz) for the sign-in notice's press, (ni) for the pad read path
and the `P2_PAD_TEST_PRESS` evidence, and (lg) for the scripted-button overlay.

## (lz) pad read cadence, key event delivery, screen switch state

**Pattern.** `python3 tools/ref_search.py 'pad read cadence key event posted no screen receives it'`

**Hits.** None.

**NOT COVERED.** ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4,
liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
resogun-recomp, shadPS4, uplift, vulkan-ps4.

**Why the gap is real.** A reference emulator owns the pad only up to `scePadReadState`; what a guest does
with the 0x80-byte record afterwards, when it polls, and which of its own screens receives a key is guest
code, so no reference has a host-side rule for it. The pass therefore attributes no code; the two
constants it names are read from GPCS4 for the record (`SceModules/SceSystemService/sce_systemservice_types.h:19`
for `ENTER_BUTTON_ASSIGN` = id 1000, `sce_system_param.h:97`/`:99` for the 0/1 values), and the guest never
queries them.

## (ai) module begin and the screen switch's state-0 wait

**Pattern.** `python3 tools/ref_search.py 'module begin flag begun state set by owner update not by the module itself'`

**Hits.** None.

**NOT COVERED.** ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4,
liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
resogun-recomp, shadPS4, uplift, vulkan-ps4.

**Why the gap is real.** Every checkout is an OS/GPU HLE: none models an engine module lifecycle, so no
reference can say which function marks a module "begun" or in what order a title begins its front-manager
modules before starting a load. The answer this pass ships is read from this game's own image
(`0x402ed00c` is the only store of 1 at `module+0x3c`, inside the begin `0x402ecff0` itself) and is verified by a
guest run. No code is copied; the sweep only records that the question has no upstream answer.

## Current blockers (added 2026-12-13, (ai))

| # | Blocker | Root cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B10 | Screen switch `0x403000a0` sits in state 1: `[switch+0x88]+0x1c` never becomes 1 | The controller `[switch+0x88]` (class `0x40c37300`) is built and then never updated or messaged; nothing in a whole run writes any of its 0x220 bytes (`P2_WATCH_CTLOBJ`, `out/logs/ma7.log`), and its own class holds no writer of `+0x1c` at all. The phase store that exists (`0x40327274`, `movl $0x1,0x1c(%rbx)`) is in another class's method and gets 0 hits (`P2_CODE_COUNT`, `out/logs/ma12.log`) | state 0 -> 1 now works (this pass); needs the owner that should dispatch an update into `0x40c37300`; B2's `+0x1c` writer (`0x40352410`) targets a *different* class (`0x40352xxx`, the model state 1 reads through `0x40352660`), so B2 and B10 are separate objects | open | `guest-verified` for the state-0 gate (state now 1, `p1=p2=1`, exit 0); B10 itself `implemented` only as a probe |

## (aj) the TitleStateController's phase and its initialisers

**Pattern.** `python3 tools/ref_search.py 'state controller scene map initialiser owner dispatch'`

**Hits.** None.

**NOT COVERED.** ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4,
liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
resogun-recomp, shadPS4, uplift, vulkan-ps4.

**Why the gap is real.** The initialiser order of an engine's state controller and the scene registry its
`+0x48` slot is filled from are game-engine behaviour that an HLE checkout does not model. The order used
here is read from this image (`0x40353d80`, `0x40353420`, `0x40353470`, `0x40353960`) and measured in a
guest run; no code is copied.

## B10 update, 2026-12-13 (aj)

| # | Blocker | Root cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B10 | Screen switch sits in state 1 (`[switch+0x88]+0x1c != 1`) | The phase raiser `0x40353960` has one caller, the message tail `0x40353952` in `0x40353900`, which no dispatch in a run reaches; the class's own initialisers (`0x40353d80`, `0x40353420`, `0x40353470`) never run, so `+0x338` is `0x10` and `+0x48` is 0 | state 0 -> 1 works ((ai)); the port can run the initialisers and the raiser (`P2_CTRL_ADVANCE=1`) and then reaches `+0x1c=1` / state 2, but `+0x330` becomes `0x40cb09a0` (a data address, not the title scene), the frame blanks and the rate falls 44 -> 10 flips/s | open (phase reachable, scene wrong) | `guest-verified` for `+0x1c=1` and state 2 (`out/logs/mv9.log`); the blank frame and the 10/s rate are measured in `mv10`/`mv11` |

## (ak) the scene registry behind the TitleStateController's `+0x48`

**Pattern.** `python3 tools/ref_search.py 'scene registry record table linear name lookup'`

**Hits.** None.

**NOT COVERED.** ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4,
liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
resogun-recomp, shadPS4, uplift, vulkan-ps4.

**Why the gap is real.** A title's scene table is engine content loaded from the game's own assets; an HLE
checkout supplies the file system but never the table. The layout used here is read from this image
(`0x403598a0`) and measured in a guest run; no code is copied.

## B11, opened 2026-12-13 (ak)

| # | Blocker | Root cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B11 | The TitleStateController's scene lookup returns 0, so the phase raiser builds a stand-in scene (`+0x330 = 0x40cb09a0`) and the frame blanks | The record array at `[ctl+0x308]` (`begin` `+0x310`, `end` `+0x318`) holds **0 records** (`[ctldump]`, measured): `0x40359150`, the asset load that fills it from `0x4035349b`, leaves it empty, and `0x403598a0` returns 0 at `0x403598c2` before any name compare | needs the asset behind `0x40c56968` (a descriptor, not a C string) to load through the port's resource layer; B10's message delivery is separate (the type-1 message does arrive at `0x403514a0` but is dropped by `[ctl+0x34] = -1`) | open | `[ctldump]` in a live run: `vec(+0x310)=0x…7b5c..0x…7b5c n=0`; with the (aj) opt-in the switch reached state 2 and the frame drew black, which is the consequence measured |

## (am) the widget table at `+0x308`: ctor and loader

**Pattern.** `python3 tools/ref_search.py 'hud widget table asset load by name strcmp records'`

**Hits.** None.

**NOT COVERED.** ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4,
liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
resogun-recomp, shadPS4, uplift, vulkan-ps4.

**Why the gap is real.** A title's widget table comes from the game's own asset; an HLE checkout serves the
file system but never the table. The layout is read from this image (`0x40359130`, `0x40359150`,
`0x40359410`, `0x403594c0`, `0x403598a0`) and measured in a guest run; no code is copied.

## B11 closed by (am), B12 opened

| # | Blocker | Root cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B11 | The table at `[ctl+0x308]` was empty, so the name lookup returned 0 | **Fixed**: no ctor had run on this path, so `[container+0x20]` held a stale non-zero byte and `0x40359150` returned at `0x40359173` before loading. Running `0x40359130` then `0x40359150` (the app's own order) fills it | none | **closed** | guest-verified: `n = 10`, names readable (`out/logs/mx3.log`, `mx4.log`); frame and rate unchanged |
| B12 | The lookup key `&[ctl+0x20]` is empty, so `+0x48` stays 0 and the phase raiser `0x40353960` is skipped | Nothing sets the name string (data `+0x28`, size `+0x40`) on this path; it is the widget name the object asks for | needs the producer of that name (a message or a resource binding) | open | `[frontmgr] controller lookup 0x40353470 -> +0x48=0x0 n=10 phase=0` (`out/logs/mx6.log`) |

## (ao) tutorial director name: no producer in the image

**Pattern.** `python3 tools/ref_search.py 'tutorial director find tutorial by name registry 0x150'` — **NOT
COVERED** by all 20 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport,
fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
resogun-recomp, shadPS4, uplift, vulkan-ps4).

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B12 | The switch cannot reach state 2: the tutorial director's name (`ctl+0x28` buffer, `ctl+0x40` length) is empty, so `0x40353470` finds nothing and phase never becomes 3 | **No producer exists in the image.** The only writer of the name is `0x40353850`, which assigns the empty literal `0x40968c38`; there is no `call 0x40353470`/`0x40353850`/`0x40353960` and no `call *0x1c8(%r…)` anywhere, so the caller that would pick a tutorial is absent | needs the front-end flow owner that selects a tutorial (a level or tutorial descriptor resource) | open | `[frontmgr] tutorial name at ctl+0x20 is empty … n=10 phase=0` (`out/logs/mx7.log`); frame sha unchanged |
| B13 | The type-1 message is dropped at `0x403514c9` while `[ctl+0x34] == -1` | **Not a blocker for the name**: `0x403514a0` is a countdown tick (decrement at `0x403514ce` while positive); `-1` is the idle value written only by the teardowns `0x40350fb8`/`0x40351230` | none | closed as a wrong lead | disassembly of `0x403514a0`, `0x40350fb8`, `0x40351230` |

## (ap) vtable slot dispatch and the message pump

**Pattern.** `python3 tools/ref_search.py 'vtable slot dispatch message pump update handler'` — **NOT
COVERED** by all 20 checkouts.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B12 | `[switch+0x88]+0x1c` never becomes 1, so state 1 never leaves | The writer `0x40353960` is reachable only through vtable slot `0x1c8` (`0x40353900`), whose only dispatcher is the per-frame update `0x40014030` (calls `*0x1c8` at `0x40014218`). That update **never runs**: traps at `0x14030`/`0x141c2`/`0x14200`/`0x14218` report no hit | the owner of `0x40014030` (queue at `0x40c53270`) is not ticked; needs that subsystem | open | `out/logs/pump2.log`, `pump3.log` |
| B14 | The title is left only by a press: state 0 waits for input | **Not a bug.** With `P2_PAD_SCRIPT` the app's own handler moves 0 -> 1 at 7.48 s | none | closed (behaviour confirmed) | `out/logs/sc1.log` |
| B15 | State 1 needs phase `1`, not `3` | `0x403000e6: cmpl $0x1,0x1c(%rdi)`; the `==3` predicate is slot `0x1e8` and answers a different question | none | closed (reading corrected) | disassembly `0x403000e6` |

## (aq) PopNet / OrbisProfileData pump gate

**Pattern.** `python3 tools/ref_search.py 'popnet orbis profile net message pump update'` — **NOT COVERED**
by all 20 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4,
liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
resogun-recomp, shadPS4, uplift, vulkan-ps4).

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B12 | `TitleStateController` (`[switch+0x88]`, vtable `0x40c37300`) never raises `+0x1c` to 1, so state 1 never leaves | Its only writer `0x40353960` is reachable only from slot `0x1c8` = `0x40353900`, and **no code in the image dispatches that slot**: the one `call *0x1c8(%r…)` in the front-end range is `0x40014218`, inside `CPopNetOrbis`'s own message pump | needs the registration that would dispatch a `TitleStateController`'s slot `0x1c8`, or the producer of its tutorial name | open, re-scoped | trap at `0x353900` no hit; `[ctlvt]` RTTI; `out/logs/pump5.log` |
| B17 (supersedes the ap reading of B12) | `0x40014030` never runs | **Not a blocker for the title**: it is `CPopNetOrbis`'s pump, gated at `0x40003111` by `Sexy::OrbisProfileData` slot `0xc0` returning 0 (measured `al = 0`) | `0xc0` of vtable `0x40c3b540` (target at `0x40c3b600`) | closed as a wrong lead | `out/logs/pump6.log`, `vt7.log` |


## (ar) the save-data store and the condition fields

**Pattern.** `python3 tools/ref_search.py 'save data dir name search store directory listing'` — **NOT
COVERED** by all 20 checkouts.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B18 | `sceSaveDataDirNameSearch` could never return a hit | **Fixed**: the condition's `titleId`/`dirName` are pointers (the old inline read overwrote one with the other), and the search had no store. It now reads a host-backed store and filters with the real pattern | none | closed | unit test 2/2 with a temporary store (`tests/test_savedata.c`) |
| B19 | The save-data exports are not exercised by the guest | The app runs its own save check only after the front end leaves the sign-in notice; every run of this pass stayed at state 1 and called none of the three exports | B12 | open | `grep -a sceSaveDataDirNameSearch` finds no line in `out/logs/sd1.log`, `sd2.log`, `sd4.log` |


## (as) TitleStateController construction and size

**Pattern.** `python3 tools/ref_search.py 'title state controller phase started message handler'` — **NOT
COVERED** by all 20 checkouts.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B12 | `[switch+0x88]+0x1c` never becomes 1 | The object is a **0xa8-byte** `TitleStateController` (ctor `0x40350980` at `0x402fa74b`), which has no `+0x330`/`+0x338`. Its vtable slot `0x1c8` = `0x40353900` and its callee `0x40353960` read those fields, so they are a **larger class's** methods that the guest never dispatches on this object | needs that larger class's instance and its registration | open, re-scoped again | `out/disasm/load0.txt` `0x402fa73b`-`0x402fa750`; ctor `0x40350980` field list |
| B20 | The port wrote past the controller (`ctl+0x308`+) | **Fixed**: `front_controller_advance()` and `P2_CTRL_ADVANCE` deleted; the (am) "10-record table" was a neighbouring heap block | none | closed | frame sha unchanged, 54.6 flips/s, ctest 26/26 |


## (at) every slot-0x1c8 dispatch site

**Pattern.** `python3 tools/ref_search.py 'virtual slot dispatch by message field index handler'` — **NOT
COVERED** by all 20 checkouts.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B12 | `[switch+0x88]+0x1c` stays 0 | **No dispatcher exists in the image.** The ten `call *0x1c8(%r…)` sites were enumerated; each dispatches its own class (`0x40014218` CPopNetOrbis, `0x4031143b` a `+0x680` front-end object on `msg[+0x14]`, `0x4038ba2a` a parameterised helper, plus seven own sites). None targets `TitleStateController`, so `0x40353900`/`0x40353960` are dead code for this object | needs the controller-list table the front end would walk, or a dispatcher the image does not contain | open, exhaustively enumerated | `out/disasm/load0.txt` sites; trap at `0x353900` no hit |
| B21 | `[ctldump]` read past the 0xa8 controller | **Fixed**: the block is deleted; the log no longer describes a neighbouring heap block as a "container" | none | closed | `grep -c ctldump out/logs/nr2.log` = 0; frame sha unchanged |


## (do) the flip capture wrote cleared surfaces

**Pattern.** `python3 tools/ref_search.py 'capture presented frame fallback composed surface dump'` — **NOT
COVERED** by all 20 checkouts: no reference captures a frame out of a flip buffer it has not verified.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B22 | `flip-NNNN.png` was pure black | **Fixed**: the flip dump read the registered flip buffer, which holds the present copy only on some flips; it now falls back to the guest's recorded composed page (`p2_gnm_present_source()`) and never writes an empty surface | none | `implemented`, `guest-verified` | before: 46/46 PNGs 1 colour `00000000` (`out/tm1`); after: `out/au6/flip-0444.png` 100.0 % lit, 161 colours, viewed |
| B23 | PLAY label reads `LAY` | the guest submits the label as more than one draw and the first glyphs are not in the composed page at flip 444 | not investigated | open, new (now visible through B22's fix) | `out/au6/flip-0444.png`, viewed |
| B12 | `[switch+0x88]+0x1c` stays 0 | no dispatcher for slot `0x1c8` exists in the image (ten sites enumerated, pass (at)) | none | open | `out/disasm/load0.txt`; trap at `0x353900` no hit |


## (ge) the +0x330/+0x338 owner is `PlayLevelState`

**Pattern.** `python3 tools/ref_search.py 'RTTI type_info vtable class name resolve'` — **NOT COVERED** by
all 20 checkouts: every reference links the C++ runtime it runs, so none of them names a guest class
from a live image.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B12 | `[switch+0x88]+0x1c` stays 0 | **Re-scoped and answered**: `0x40353900`/`0x40353960` are methods of `14PlayLevelState` (vtable `0x40c36c30`, ctor `0x4034d100`, size `0x740`), which exists only after a play level begins. Its producer is `0x4034e860`, called from `0x4034e6fd` when `*(+0x7a8) == 1` | a level must start | open, producer named, 0 fetches measured (control 72) | `P2_CODE_COUNT` at `0x4034d100`, `0x4034e860`, `0x4034e6fd` = 0 |
| B24 | `[ctlvt]` read `[vt-8]` with no mapping check | **Fixed**: the read is now `p2_rtti_class_name()` with a mapping-checked reader | none | `implemented`, `unit-tested`, `guest-verified` | ctest `classname`; `[ctlvt] vtable 0x40c36c30 ... "14PlayLevelState"` |


## (go) the level-state gate `+0x7a8` and the scripted input overlay

**Pattern.** `python3 tools/ref_search.py 'RTTI type_info vtable class name resolve'` — **NOT COVERED** by
all 20 checkouts (recorded in (ge); no reference models a guest-side level-record flag).

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B25 | `PlayLevelState` Begin never runs | the gate `cmpl $0x1,0x7a8(%rax)` at `0x4034e6f1`; the field has **no immediate 1 writer** in the image - two ctors write 0/-1, one setter `0x40226d89` takes a virtual call's out-parameter, one store `0x406ba9fd` is a countdown in another class | the value 1 from the `[+0x7a0]` virtual call at `0x40226d76` | open, writers enumerated | `out/disasm/load0.txt` grep of `,0x7a8(%r...)` |
| B26 | "no screen consumes the key" | **Measured false**: the guest's own `scePadReadState` reports two separate Cross presses (`guest read #421`, `#541`, both `0x4000`) and the switch answers the first only | none | closed as a blocker | `out/logs/gx2.log`, `out/logs/gx3.log` |
| B27 | the overlay state machine was inline and untested | **Fixed**: `src/runtime/modules/p2input.c` + ctest `input_script` | none | `implemented`, `unit-tested`, `guest-verified` | ctest 28/28; same step prints as before |


## (gp) the guarded state holder behind `+0x7a8`

**Pattern.** `python3 tools/ref_search.py 'state setter guard mode lock in out parameter'` — **NOT
COVERED** by all 20 checkouts.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B25 | `PlayLevelState` Begin never runs | **Resolved as unreachable**: `+0x7a8` is written only by `SetMode(int)` at `0x40226d20` (entry), which stores the in/out word it passes to `[+0x7a0]`'s slot `+0x8` at `0x40226d76`; the image calls it **once**, from `0x401f2b60` with `mov $0xe,%esi` at `0x401f2b5b`. No call with mode 1 exists | a level/content producer this build never runs | open, no producer in image | `grep 'call 0x40226d20'` = 1 hit; `out/logs/gp1.log` |
| B28 | a missed scripted press overrode its own release | **Fixed**: the hold is a one-call pulse (`p2_input_mask()`) | none | `implemented`, `unit-tested`, `guest-verified` | ctest `input_script`; two presses still delivered |


## (gr) the static holder behind `+0x7a0`

**Pattern.** `python3 tools/ref_search.py 'state setter guard mode lock in out parameter'` and
`'level state gate flag wait begin record'` — **NOT COVERED** by all 20 checkouts (recorded in (gp)).

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B25 | the gate at `0x4034e6f1` wants mode 1 | **Narrowed to one hop**: `[+0x7a0]` is the static table `0x40c26fb0`; its `+0x8` word is the forwarder `0x407d1ef0` (`0x407d1ef0`-`0x407d1f00`), which dispatches to `[[0x40c26fb0+0x10]]` slot `+0x8`. The app sets mode `0xe` once (`0x401f2b5b`) and the forwarder cannot change it | the inner object's class (word `0x7fa548b1c870` outside the port's read range) | open, one hop from resolution | `out/logs/gq2.log` holder words; `out/logs/gq3.log` |
| B29 | no shared reader for a virtual slot | **Fixed**: `p2_guest_slot_target()` with a measured-layout test | none | `implemented`, `unit-tested`, `guest-verified` | ctest `classname`; `[ctlvt] holder slot +8 = 0x407d1ef0` |


## (gs) the holder's forward target and the segment registry

**Pattern.** `python3 tools/ref_search.py 'vtable slot forwarder null object guard'` — **NOT COVERED**
by all 20 checkouts (Expanded).

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B25 | the gate at `0x4034e6f1` wants mode 1 | **Resolved as unreachable on this path**: `[[0x40c26fb0+0x10]]` is 0, so `0x407d1ef0` jumps to address `0x8` instead of calling a mapping. The word `+0x10` is a `libstdc++.so.6` address (`base+0x5870`) that changes each run | whoever writes `0x40c26fc0` | open, cause measured | `out/logs/gs2.log`, `out/logs/gs3.log` |
| B30 | three separate `/proc/self/maps` parsers | **Fixed**: `p2_map_regions`/`p2_mem_readable`/`p2_mem_read` and `front_mapped` -> one call | none | `implemented`, `unit-tested`, `guest-verified` | ctest `classname`; `[ctlvt] holder object map:` line |


## (gw) the host pointer in guest slot 0x40c26fc0

**Pattern.** `python3 tools/ref_search.py '6F257E1569409C1E'` (NOT COVERED, all 20) and
`'p2_hle_data_export'`-style searches for ABI data objects: fpPS4 carries Sony's NID table.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B31 | what writes guest slot `0x40c26fc0` | **Answered, and not a bug**: `p2_dynlib_apply_data_slots` (`src/loader/dynlib.c:466`) writes the libc import `0x6F257E1569409C1E` (`_ZTVN10__cxxabiv117__class_type_infoE`). The host address is the ABI address point the guest compares with `typeid()` (`tests/test_rtti.cpp:69`); a guest copy was tried and reverted. The loader now names such imports and their guest slots | none | closed, measured | `out/logs/gw1.log` (gdb watchpoint), `out/logs/hb1.log` |
| B32 | the class that owns `+0x7a8` is never built | No writable mapping holds `0x40c26fb0` at state 1, so ctor `0x4021c420` has not run; its callers `0x401f2802`, `0x402e6974`, `0x4033f9a4` are dormant | the subsystem each caller waits on | open, measured | `out/logs/gx5.log` |


## (gx) which code builds the level-state object

**Pattern.** `python3 tools/ref_search.py 'RELATIVE relocation addend image base scan'` and
`'module create object vtable slot dispatch init'` — **NOT COVERED** by all 20 checkouts.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B32 | the class that owns `+0x7a8` is never built | **Measured, narrowed**: all three ctor paths (`0x401f27f0` from `0x403154db`, `0x402e6974`, `0x4033f9a4`) count 0 hits with the code trap in force; the handler `0x401f2b20` is a vtable slot at `0x40c23170` and `SetMode` `0x40226d20` a slot at `0x40c26c70`, so the app dispatches through its own table and simply never creates the object | the module that owns the class | open, cause measured per path | `out/logs/hd_*.log`, `out/logs/he1.log`, `out/logs/hf_*.log` |
| B33 | no way to find which slot holds a function | **Fixed**: `p2_dynlib_find_reference()` + `P2_RELA_REF` / `P2_RELA_DUMP` | none | `implemented`, `unit-tested`, `guest-verified` | ctest `rela_ref`; run logs |


## (he) the init stage and the ctor that never runs

**Pattern.** `python3 tools/ref_search.py 'DT_INIT_ARRAY init_array dynamic table'` and
`'module_start init array call guest initializer'` — **NOT COVERED** by all 20 checkouts.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B34 | is the construction stage missing from the port's load path? | **Answered: no.** The image's `DT_INIT` is guest `0x40000020`, an init-array runner (`0x4000002a`-`0x40000061`); it runs exactly once per run, with `DT_INIT_ARRAY` = `0x40c52868` and size 0. The loader now parses and logs all three values | none | closed, measured | `out/logs/hi1.log`; `out/logs/hh1.log`; ctest `init_meta` |
| B32 | the class that owns `+0x7a8` is never built | unchanged: all ctor paths 0 hits, the module is not created at title state | the title state's own creation path | open | `out/logs/hd_*.log` |


## (hf) the front manager's begin and its loading record

**Pattern.** `python3 tools/ref_search.py 'loading record map realm module begin retry'` and
`'front manager screen switch state advance'` — **NOT COVERED** by all 20 checkouts.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B35 | the switch never left state 0 | **Fixed**: the port gave up the guest's own module begin `0x402ecff0` on the first 0 from the loading-record lookup `0x402df5d0(realm, 0x40c19318)`; it now waits 200 flips (`p2_front_wait`) | none | `implemented`, `unit-tested`, `integration-tested`, `guest-verified` | `out/logs/hm3.log` (`state(0x220)=1`), ctest `front_retry` |
| B36 | the title controller's `+0x1c` stays 0 | The switch reaches state 1 but `[switch+0x88]+0x1c` and `[0x90]+0x48` still read 0 | the title controller's own update | open, measured | `out/logs/hm3.log` |
| B32 | the class that owns `+0x7a8` is not built | unchanged: ctor `0x4021c420` and `SetMode` `0x40226d20` count 0 hits | B36 | open | `out/logs/hk_*.log` |


## (hg) the empty scene stack and the App's message pump

**Pattern.** `python3 tools/ref_search.py 'message pump scene stack gate input events'` and
`'SetMode interface slot rewrite mode'` — **NOT COVERED** by all 20 checkouts.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B37 | the App's message pump `0x40014030` never runs | **Measured**: the scene manager's current scene `[[0x40d1d5a8]+0x40]+0x38` is 0 all run, so `0x400030c3 je 0x40003253` skips the pump; no scene was ever pushed | the scene push | open | `out/logs/hx1.log` (`scene(mgr+0x38)=0x0`) |
| B36 | the controller's phase `[switch+0x88]+0x1c` stays 0 | consequence of B37: the raiser `0x40353960` is reached only from the pump's message handler `0x40353900`, and both count 0 hits | B37 | open, measured | `out/logs/hm3.log`, `P2_CODE_COUNT` |
| B35 | the guest's module begin was lost | **Fixed** in (hf) | none | `implemented`, `unit-tested`, `guest-verified` | ctest `front_retry`, `out/logs/hm3.log` |
| — | stale framework pointer fault | **Fixed**: the scene-name write is mapping-guarded | none | `implemented`, `integration-tested` | gdb run before/after |


## (hi) the profile driver's active record

**Pattern.** `python3 tools/ref_search.py 'active user record setter notification profile driver'` and
`'proc maps rescan module cache per frame'` — **NOT COVERED** by all 20 checkouts.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B37 | the App's message pump `0x40014030` never runs | **Narrowed**: the chain's input is the profile driver's `+0x38` (`0x403afda0`), which reads 0 although the app's own setter `0x403b01f0` (slot 0x78) runs once; the clearing path is still unknown | the record publish/clear | open, measured | `out/logs/ig3.log`, `out/logs/ih1.log`, `out/logs/ii1.log` |
| B38 | 500 ms full-memory sweep in the gate watch | **Fixed**: the module cache is kept while the pointer, mapping and vtable word match | none | `implemented`, `integration-tested` | `out/logs/ie1.log` vs `if1.log`/`if2.log` |
| B36 | the controller's phase stays 0 | unchanged: a consequence of B37 | B37 | open | `P2_CODE_COUNT` |
| B35 | the guest's module begin was lost | **Fixed** in (hf) | none | `implemented`, `unit-tested`, `guest-verified` | ctest `front_retry` |


## (jk) the driver's record word, and a value-reporting write watch

**Pattern.** `python3 tools/ref_search.py 'write watch value chained pointer field'` and
`'profile driver active record cleared zero'` — **NOT COVERED** by all 20 checkouts.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B37 | the App's message pump `0x40014030` never runs | **Narrowed again**: the port's scene-key write into `[driver+0x38]` is kept (read-back equal, same object) and the port never writes 0 there; a guest-side store clears the word while the watched page was writable, so the site is still unnamed | the guest clearing store | open, measured | `out/logs/iq1.log` (`reads back 0x…`, `scene(mgr+0x38)=0x0`) |
| B39 | the watch could not name a value or follow a pointer | **Fixed**: value read-back plus `p2_watch_write_range_chain()` / `p2_chain_target()` | none | `implemented`, `unit-tested`, `integration-tested` | ctest `pump_gate`, `out/logs/iq1.log` |
| B40 | the driver watches cost guest time | **Fixed**: armed only with `P2_DRIVER_WATCH=1` (23.2 vs 55.2 flips/s measured) | none | `implemented`, `integration-tested` | `out/logs/iq1.log` vs `out/logs/ir1.log` |


## (jl) the record word's clear edge, and a store-time value hook

**Pattern.** `python3 tools/ref_search.py 'store instruction source register decode value'` and
`'scene name cleared at load start'` — **NOT COVERED** by all 20 checkouts.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B37 | the App's message pump `0x40014030` never runs | **Dated**: `[driver+0x38]` is non-zero at flip 1 and 0 at flip 395, the load-start edge; the clearing store is a one-shot guest store the watch did not trap | that guest store's RIP | open, measured | `out/logs/ix1.log` (`[driverfield] flip 1 … / flip 395 … 0x0`) |
| B41 | the watch could not report a store's value | **Fixed**: `store_value_at()` + `p2_store_src_index()` print RIP, value and side (`guest`/`port`) without single-stepping | none | `implemented`, `unit-tested`, `integration-tested` | ctest `pump_gate`, `out/logs/is1.log` |
| B42 | the port's substitute at `[driver+0x38]` | it is load-bearing: removing it stalls the run at 0.1 flips/s | the app's own scene name | open, measured | `out/logs/iy1.log` vs `out/logs/iz1.log` |


## (jm) the record word's clear is not a store through its own mapping

**Pattern.** `python3 tools/ref_search.py 'page protection watch misses unmapped zeroed field'` — **NOT
COVERED** by all 20 checkouts.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B37 | the App's pump `0x40014030` never runs | **Narrowed**: `[driver+0x38]` goes to 0 with its page protected for the whole window and no store reported, same object and vtable | the mapping change (allocator / alias) | open, measured | `out/logs/jm12.log` (`[driverfield] flip 399 … 0x0`, no `store` line) |
| B43 | a watched page left read-only stalled a run at 0 flips/s | **Fixed**: the out-of-span branch restored read/write, and a repeat watch passes one store through with `TF` | none | `implemented`, `unit-tested`, `integration-tested` | `out/logs/jm1.log` (0.0) vs `out/logs/jm12.log` (32.5) |


## (jn) the named writer of `[driver+0x38]`

**Pattern.** `python3 tools/ref_search.py 'hardware breakpoint perf_event_open write watch'` — **NOT
COVERED** by all 20 checkouts.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B37 | the App's pump `0x40014030` never runs | **Named**: the app's own setter `0x403b01ff` (`48 89 73 38`) stores 0 into `+0x38` at the load-start edge, announced through slot `0x8`; the App's read then sees 0 | why the app detaches the record, and what should re-publish it | open, measured | `out/logs/jn12.log` (`the store to +0x38 came from RIP 0x403b0203`, `field 0x0`) |
| B44 | a page watch cannot report a store that lands in its own pass-through window | **Answered**: use a hardware write breakpoint, which has no page granularity | none | `implemented`, `unit-tested`, `guest-verified` | `out/logs/jn12.log`, ctest `pump_gate` |


## (jo) the detach store's registers and its missing caller

**Pattern.** `python3 tools/ref_search.py 'perf sample user stack return address caller'` — **NOT COVERED** by
all 20 checkouts.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B37 | the App's pump `0x40014030` never runs | the app's own setter `0x403b01ff` stores 0 into `+0x38` (registers: `rsi=0`, `rbx` = driver, RIP `0x403b0203`); its caller is not in the sampled frame | naming the caller; the state that should re-publish | open, measured | `out/logs/jo7.log` |
| B45 | a hardware sample's frame does not hold the guest return address | `[rbp+8]` = `0xe09dac5099ae1d94`; the only image value in the `rsp` window is another call's return address | `PERF_SAMPLE_CALLCHAIN` is refused for breakpoints | `unknown`, measured | `out/logs/jo7.log` |


## (jp) the front-end notification, the observer dispatch, and the publish/detach split

**Pattern.** `python3 tools/ref_search.py 'vtable slot thunk observer notification dispatch'` — **NOT
COVERED** by all 20 checkouts.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B37 | the App's pump `0x40014030` never runs | the detach is announced to `[[[0x40d1d5a8]+0x900]+0x8]` (thunk `0x4017a230`) whose measured caller is the observer broadcast `0x4039eb50` (`call *0x28`), but the sampled hit is the publish (`rsi` non-null) | a hit cap on the INT3 probe so the detach's `rsi = 0` hit is captured | open, measured | `out/logs/jp6.log`, `out/logs/jp1.log` |
| B46 | the INT3 probe reports one hit per address | the detach and the publish both enter `0x4017a230`, and only the first is logged | none | open, measured | `out/logs/jp6.log` (1 hit, `rsi` non-null) |


## (jq) the repeatable INT3 probe, the 4-byte timer read, and the fade's real state machine

**Pattern.** `python3 tools/ref_search.py 'INT3 breakpoint trap restore single step hit cap'` and
`'hardware breakpoint perf_event_open write watch'` — **NOT COVERED** by all 20 checkouts
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4). Nothing was copied.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B46 | the INT3 probe reports one hit per address | **Fixed**: `P2_BREAK_HIT_CAP` (default 1, cap 1024) single-steps and re-arms a bounded number of times; malformed input falls back to 1; pending step matched by host TID and site | none | `implemented`, `unit-tested`, `guest-verified` | ctest `breakpoint`; `out/logs/jq15.log` (64 hits at `0x351c0d`), `out/logs/jq23.log` (128) |
| B47 | the screen-manager timer read as `0.0` | `p2_read_qword` rejects an 8-byte read at `timer+0xc`, so the float at `+0xc` was never read; the fields are 4-byte aligned | none | **Fixed**: `p2_read_u32` | `out/logs/jq14.log` (`telapsed=0x0`) vs `jq23.log` (`0.000 -> 500.000`) |
| B48 | the pending `FadeToBlackTransition` was called stuck in state 3 | **Refuted by measurement**: the state machine runs 2 (31 hits, timer 0→500) → 3 (31 hits, timer 0→500) → 4 (60 hits waiting on the target's `vt[0x50]`), then state 5 and the pending clears. The transition's `+0x40` timer is the *same object* as the manager's `+0x48`, not a separate, unread timer | the target's readiness in state 4 | open, measured | `out/logs/jq23.log` (`pending state+0x8=2/3/4`, `ptdone=1`, `ptelapsed=…500.000`, final `pending+0x80=0x0`) |
| B49 | the controller's state-0 gate read `[ctl+0x60]+0x88 == 0` | consequence of B48: while a pending transition exists the manager clears `+0x88`; only after the pending clears (hit 128 in the probe run) can the next tick open the gate | B48, then the controller's state-2 body | open, measured | `out/logs/jq23.log`; `out/logs/jq15.log` (`state(0x220)=2 … +0x1c=1` at flip 518) |
| B50 | the App's pump `0x40014030` still skips at the state-2 edge | the scene is present (`[driver+0x38]` non-null) but `OrbisProfileData+0xb0` bit 0 is 0, so `pump_gate=0`; the only writer `0x403b1460` counts 0 hits in a plain 25 s run | the profile completion routine | open, measured | `out/logs/jq15.log`, `out/logs/jq20.log` (`0 hit(s) at guest 0x3b1460`) |

## (jr) the loader dropped the RELA addend: RTTI vptrs pointed 16 bytes before their vtables and `__dynamic_cast` faulted

**Pattern.** `python3 tools/ref_search.py 'R_X86_64_64 addend RELA data relocation'` and
`'Itanium vtable address point dynamic_cast type_info'` — **NOT COVERED** by all 20 checkouts
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4).

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B51 | `__dynamic_cast` faults in `__do_upcast` reading `0x6` | the loader discarded the RELA addend on every `R_X86_64_64` data import; each RTTI slot has `A = 0x10` (Itanium vtable address point), so the slot held `_ZTV...` instead of `_ZTV...+0x10`; the host `__do_upcast` read the word before the type_info and followed `0x6` | none | `implemented`, `unit-tested`, `guest-verified` | ctest `data_slot_addend`; `out/logs/jr7.log` (pre-fix SIGSEGV address 0x6) vs `out/logs/jr9.log` (exit 0, 880 flips, state 3); `out/logs/jr11.log` (cast answers) |

## (js) the TitleScene's readiness slot and the profile's bit-0 writer

**Pattern.** `python3 tools/ref_search.py 'sceNpCheckNpAvailability availability online id'` and
`'map find widget readiness loader request done'` — **NOT COVERED** by all 20 checkouts
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4). Nothing was copied.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B50 | the App's pump `0x40014030` never runs | **Superseded by B52**: the "only writer `0x403b1460`" is a getter (`mov 0xc7(%rdi),%al ; ret`); the writer is `0x403b154a` inside the `GetNetworkPrivlegesThread` body `0x403b0ea0`, and it is reached when the guest presses Cross | the guest's own thread start at `0x403afa6e` | closed by measurement | `out/logs/js6.log` (4/4 hits at `0x3b154a`) |
| B52 | `SingleplayerModeState` readiness and the profile completion were read as one term | `0x402bc200` (`TitleScene vt[0x50]`) is `0x402be7f0(widget) && 0x402cf1c0(loader)`; `0x402be7f0` is true when a key is absent **or** its value byte `+0x8` is non-zero, and `widget+0x5c` is 0. The widget map holds key `0` with `val+8 = 1`, key `64` is absent and `+0x5c = 0`, so the term answers 1. The vtable slots were read from the RELA table, not assumed | none | `implemented`, `guest-verified` | `out/logs/js3.log` (`[title] ready … term=1`), `out/logs/js6.log` |
| B53 | the profile bit `+0xb0` bit 0 was reported never set | `0x403b1470` clears `+0xb0`, then `sceNpCheckNpAvailability(req, profile+0x90)` at `0x403b153b` must answer non-negative before `0x403b154a`; the thread is only started when `profile+0xb4 != 0` and `profile+0x30` is null, which a Cross press drives | the pad script | `guest-verified`: 4/4 hits | `out/logs/js6.log` (`0x3b0ebe` 4/4, `0x3b154a` 4/4, `[watch] … sceNpCheckNpAvailability … 0x55f7fa5172a0`); `out/logs/js5.log` (mask `0x2000`, 0 hits) |
| B54 | the front-end switch reaches state 5 and falls back to state 2 | open: the pending transition installed at that edge is not yet read | B53 | open, measured | `out/logs/js6.log` (`state(0x220)=5` then `2`), `out/logs/js7.log` (`state 0 -> 1 -> 2`) |

## (jt) B54: the switch's state-5 exit, its writer, and the phase that installs a screen

**Pattern.** `python3 tools/ref_search.py 'screen manager state machine wait flag then home state'` and
`'profile job sub-state phase store controller transition'` — **NOT COVERED** by all 20 checkouts
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4). Nothing was copied.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B54 | the switch "falls back" from state 5 to state 2 | **Refuted**: `0x403001a4`-`0x403001de` is state 5's whole body and its only exit is state 2, gated on `[[switch+0x98]+0x19] != 0`; the flag is written by the guest at `0x403498d0` (store controller update, chain `0x40349bb1 <- 0x40806ada <- 0x4033e915`). State 2 is the machine's home state; forcing state 5 to persist would spin for ever because no other edge leaves 5 | none | closed by measurement | `out/logs/js8.log`, `out/logs/js11.log` (`[gate] write … +0x19 … at rip 0x403498d0`), image jump table `0x40300220` |
| B55 | the switch never reaches state 4 (the screen installer) | state 2 -> 4 needs `[[switch+0x90]+0x48] == 3`; `[switch+0x90]` is `Sexy::MainMenuStateController` (vt `0x40c2f8f0`) and its `+0x48` is the profile job's sub-state. Every writer in a 150 s run is `0x402f7e43` (4), `0x402f7bd0` (5), `0x402f75b3` (0), `0x402f7672` (1), `0x402f6b03` — the cycle is 5 -> 0 -> 1 -> 4 -> 5 and 3 is never written. The dispatcher that writes 3 is `0x402f7b40` (jump table `0x402f7bb0`: `1 -> +0x48 = 3`, `3 -> job body 0x402f7d80`), reached only as the `std::function` target `0x402f7bd0` built at `0x402f7e15`-`0x402f7e25` | the task/callback delivery `0x40809ea0` uses | open, measured | `out/logs/js11.log` (writers), `out/logs/jt1.log` (probe armed, run did not reach state 5) |
| B56 | the profile job body `0x402f7d80` skips its work whenever a scene exists | `Sexy::ProfileManager` `vt[0x88]` (`0x40448090`) forwards to `[[0x40d1d5a8]+0x40]->vt[0x88]` = `0x403b0430`, which returns 1 unconditionally, so the body takes `0x402f7ec5` and reports NP status `0x80550006` (SIGNED_OUT) through `0x4039fca0` | B55 | open, measured | image RELA addends (`0x40c3b490` slot 0x88), `0x403b0430`, `0x402f7d80` |

## (ju) B57: the profile job's result records are never inserted

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B57 | the switch's phase 3 (the only value that maps state 2 to the screen installer, state 4) is never written | both writers of phase 3 live inside dispatchers that read a *record* from the tree at `[controller+0x58]` (`+0x20` result, `+0x30` payload; `0x402f7349` walk, `0x402f7360` `0x403630e0`, `0x402f73d5` `mov 0x20(%rbx),%ebx`, jump table `0x402f77f4`; the sibling is `0x402f7b20` / table `0x402f7bb0`). The job body `0x402f7d80` runs and writes phase 4 and its `std::function` target `0x402f7bd0` writes phase 5, but no node is ever present, so the dispatchers fall through at `0x402f7453` | the producer that inserts the result record | open, measured | `out/logs/jt4.log`: `0x2f7e43` 2 hits, `0x2f73f0` / `0x2f7b7b` / `0x2f7426` 0 hits at 19.6 flips/s |

## (kb) B55/B57: the phase-3 dispatch waits on six async jobs that never complete

**Pattern.** `python3 tools/ref_search.py 'async job completion flag poll dispatch queue'` and
`'task queue worker thread completion delegate'` — **NOT COVERED** by all 20 checkouts (ChonkyStation4,
EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration,
oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift,
vulkan-ps4). Nothing was copied.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B55 | the switch never reaches state 4 (the installer) | the only writer of phase 3 that is live is the store `0x402f7426` inside the parent's message handler `0x402f7130` (slot `0x68` of the vtable at `0x40c2f8f0`, RELA slot `0x40c2f958`). The second candidate, `0x402f7b20`/`0x402f7b7b`, has no caller and no RELA reference: dead code | B57 | open, measured | `out/logs/kb1.log` (handler hits, msg types 5 and 9), `out/logs/kb4.log` (64 predicate calls, 0 dispatches) |
| B57 | the parent's six queued jobs never report done, so its queue walk never dispatches | the walk `0x402f7349` -> `0x402f7364` calls `0x403630e0(node+0x30)`, which is `mov (%rdi),%al`. The byte is created and zeroed by `0x402f6bd0` (`0x402f6c21`), which also builds the `0x130` task, stores the setter `0x403630d0` as its completion (`0x402f6c5a`) and the `0xf8` job with vtable `0x40c2da40+0x10`. The setter never runs for these jobs: every observed `0x3630d0` hit returns into `0x40351dc8`, the title's own caller | the runner that should call the job's `Run` | open, measured | `out/logs/kb2.log` (`size(0x60)=6`, `status(0x68)=3`), `out/logs/kb3.log` (`0x2f6bd0` 3 hits, `0x3630d0` 3 hits, none from this pipeline), `out/logs/kb4.log` |
| B58 | the child controller at `[parent+0x98]` never activates | the parent forwards a message to it only when its `vt[0x10]` answers non-zero (`0x402f717a`, the `je` at `0x402f717f`); the live child is `"18ChangeProfileState"` (vt `0x40c2f830`) with `active(0x18)=0` and `load(0x50)=0`, and its activation entry `0x402f61a0` is never called | the cascade that activates a screen's child controllers | open, measured | `out/logs/kb2.log` (`child(0x98) ... active(0x18)=0 load(0x50)=0`) |

## (kc) B57: the queue record layout and the group's start are read; the runner is still unnamed

**Pattern.** `python3 tools/ref_search.py 'task group sub-task start completion delegate'` and
`'async task pump thread hand off work'` — **NOT COVERED** by all 20 checkouts (ChonkyStation4, EmuFive,
GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries,
opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4).
Nothing was copied.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B57 | the six queued records never report done, so the phase-3 dispatch never runs | the record the walk needs is present (codes 0, 1 and 2 are seen at `[node+0x20]`), but `0x403630e0([node+0x30])` reads a byte that stays 0. The 0x130 task group does start its sub-tasks (`0x402e3490` enters its loop), and the setter `0x403630d0` still never returns into this pipeline | the sub-task `0x402e2f20` starts and the worker it reaches | open, measured further | `out/logs/kb5.log` (walk hits, node codes 0/1/2, `[rdi]=0x0`), `out/logs/kb6.log` (`0x2e34c4` 2 hits), `out/logs/kb7.log` (node qwords) |
| B59 | `[node+0x30]` is not the group base `0x402f6bd0` stores | at the walk's call the argument's `[0x40]` is `0x40c2d850` (the group vtable) and `[0x20]` is `0x130` (the group size), so the argument points inside a group-shaped block, not at a record field that holds the group. The map value's offset in the node is therefore not yet known: `+0x20` holds the code (0/1/2) and `+0x30` holds this pointer, which contradicts the insert's store order | the true value offset and the group base | open, measured | `out/logs/kb5.log` (`rdi`, `rdi20`, `rdi40`, `rdi.vt`), `out/logs/kb7.log` (node qwords), `0x402f6eaf`-`0x402f6ee3` stores |

## (kd) B57/B55: the runner hop ends in guest async state, not in an emulated call

**Pattern.** `python3 tools/ref_search.py 'task manager async tree element callback field'` and
`'job scheduler completion callback registry'` — **NOT COVERED** by all 20 checkouts (ChonkyStation4,
EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration,
oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift,
vulkan-ps4). Nothing was copied.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B55 | the switch never reaches state 4 | unchanged: phase 3 needs a ready queue record, and the record's done byte is set only by the guest's async completion | B57 | open, wall recorded | `out/logs/kb4.log` (64 predicate calls, 0 dispatches) |
| B57 | the front-end jobs never report done | the start chain is a tree of groups (`0x402e3490` -> `0x402e2f20` -> `0x402e3050`, each a `+0x128`/`+0x129`-gated walk over a 0x30-byte vector) and the leaf is invoked through a **raw function-pointer field** at element `+0x28`, not a vtable slot. Every condition on the chain is a guest field; the only imports are the allocator and `0x402df5d0`, and both answer. No emulated export on this path returns a wrong value | ground truth of the retail console's task completion at this screen | open, **wall** | `out/logs/kd1.log` (element pointers, `[rdi]=0x40c1fd10` is data, not a vtable), `0x402e2f20`, `0x402e3050`, `0x402e8ed0` |
| B59 | `[node+0x30]` is not the group base | still open; the record layout is not required to explain the wall above, because the done byte's setter is bound to a map element and not to a record field | - | open | `out/logs/kb5.log`, `out/logs/kb7.log` |

## (ke) B55/B57 reclassified by emulator ground truth; the frame dump is the new top blocker

**Pattern.** `python3 tools/ref_search.py 'frame capture x11grab headless emulator window'` and
`'screenshot dump presented surface'` — **NOT COVERED** by all 20 checkouts (ChonkyStation4, EmuFive,
GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries,
opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4);
the capture is this project's own tooling. Nothing was copied.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B55 | the switch never reaches state 4 | **not a defect**: the retail front end does not enter the store installer either. The reference capture shows the title and no screen install, with no input, for the whole 120 s run | none | closed (not a defect) | `out/ref-peggle2/frames/frame-0120.png`, `frame-0180.png` (title, PLAY, EA line, identical apart from nothing); `out/ref-peggle2/shadps4.log` rc=124 crash_lines=0 |
| B57 | the front-end jobs never report done | **not a defect**: the same idle state is what the console shows here; the guest's async tree is waiting with the machine on the title | none | closed (not a defect) | same capture; `out/logs/kb4.log` for the port side |
| B60 | the port's frame dump holds cleared surfaces, not the composed picture | `scripts/headless_probe.sh --frames` dumps frames that read one colour (`A out/frames: coloured=0 best_colours=1 median_lit=0.0%`) while the reference side reads 1,362 median colours at 100.0 % lit; the composed 1080p title was only ever captured through `out/jb1` | the presenter's composed buffer in the dump path | open, **top blocker** | `tools/frame_compare.py out/frames --against out/ref-peggle2/frames` (colour ratio 0.001, "the first side did not render") |

## (lf) B60 root cause: no draw resolves to a registered flip buffer

**Pattern.** `python3 tools/ref_search.py 'colour buffer target matches registered framebuffer'` and
`'address aperture offset translate gpu address'` — **NOT COVERED** by all 20 checkouts
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4). Nothing was copied.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B60 | the port writes no presented frame: every dump is empty | **corrected and measured**: it is not the dump path alone. `[compose]` reports 28 composition attempts in a 20 s run and every one ends `-> buffer -1`, because the draw's colour-buffer word (`0x01f9bf80`, `0x01f7cd80`, `0x01f7c400`) matches neither registered flip buffer (`0x6001fb160000`, `0x6001fc768000`) in `xform_scanout_of()` (`src/runtime/modules/libgnmdriver.c:2031`). With `presented` always -1, `g_present_composed` never rises (`:12581`, `:13739`) and no copy reaches a flip buffer | the aperture-offset form that `xf_resolve(addr & 0xffffffffu, ...)` already handles (`:369`) | open, **top blocker**, root cause named | `out/logs/lf2.log` (28 x `-> buffer -1`), `out/logs/lf3.log` (60 s, same, 10.2 flips/s), `out/logs/headless.log` (buffer addresses) |
| B61 | the `P2_FRAME_DUMP` path could write a cleared surface | fixed: `dump_frame()` now reads the registered buffer, then `p2_gnm_present_source()`, then the composed buffer alias, and only writes an empty surface when `P2_FRAME_DUMP_ALL` asks; `scripts/headless_probe.sh` no longer forces that flag and its default `--min-flips` is 44, the bottom of the measured band | none | closed, implemented | `out/logs/lf2.log`, `out/logs/lf3.log` (no cleared PNG written); `scripts/headless_probe.sh --seconds 20` = 49.0 flips/s, verdict OK |

## (lg) the frame dump's gate, the capture window, and the colour ratio

**Pattern.** `python3 tools/ref_search.py 'frame dump gate presented composed buffer capture'` and
`'presented surface capture screenshot presence check'` — **NOT COVERED** by all 20 checkouts
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4). Every reference that presents a frame hands the guest's own swapchain
image to the host window (`shadPS4/src/video_core/renderer_vulkan/vk_presenter.cpp`), so none of them
keeps a capture gate at all; the gate is this port's own device and this port's own bug.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B60 | the port's frame dump holds cleared surfaces, not the composed picture | **superseded (lg)**: the surfaces are not cleared. `dump_frame()` returned at `!p2_gpu_present_composed()`, a flag that only the routes writing a registered buffer directly set, so its own read order (registered buffer, alias, composed page, last composed buffer) never ran while the flip-time measurement on the same buffers read 2,073,600 non-black pixels | none | closed, **fixed (lg)**, `libvideoout.c` `dump_frame()` | 0 PNGs with the gate reverted (`work/logs/lg1.log`) against 4 PNGs of 2,073,600 non-black each (`work/logs/lh1.log`) and 40 PNGs (`work/logs/lh3.log`) |
| B60a | no draw resolves to a registered flip buffer | **refuted (lg)**: `[target] draw #8: CB_COLOR0_BASE 0x1fc7680 is the surface a flip presents` in `work/logs/lf2.log`, the very log (lf) quoted; `xform_scanout_of()` matches the composition draw's word | none | closed, not a defect | `work/logs/lf2.log`, `work/logs/lg2.log` |
| B62 | the title is not captured by a 20 s probe run | the first composed flip of this build lands at about 55 s of wall time, so a 20 s window (`scripts/headless_probe.sh --seconds 20`) measures the flip rate and the exports, never the picture | none | measured, open for the harness | flips 425-428 at 70 s (`work/logs/lh1.log`); flip 400 at 75 s still mid-composition, 50.0 % pure black |

## (lh) the title's leading text cells: absent from the guest's own vertex records

**Pattern.** `python3 tools/ref_search.py 'glyph cache atlas entry per font size missing quad'` and
`'small caps text run drops first character'` - **NOT COVERED** by all 20 checkouts
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4). The glyph table and the small-caps transform are the game's own code and
data, so no reference project holds an implementation to copy; the measurement below is this port's own.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |

## (lj) the title's glyph append chain, and the rule behind the lost cell

**Pattern.** `python3 tools/ref_search.py 'glyph cache atlas entry per font size missing quad'` and
`'small caps text run drops first character'` - **NOT COVERED** by all 20 checkouts (ChonkyStation4,
EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration,
oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift,
vulkan-ps4). The run splitter and the glyph table are the game's own code, so there is no upstream
implementation to copy; the measurement below is this port's own.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |

## (oc) thread inventory and the sceKernelUsleep contract

**Pattern.** `python3 tools/ref_search.py 'sceKernelUsleep sleep remaining time'`,
`'PthreadCondWait guest thread inventory'`. shadPS4 `src/core/libraries/kernel/time.cpp` (`sceKernelUsleep`
forwards to `usleep`, i.e. the whole requested time), RyGT `libkernel/EventFlag`. The title's own thread-entry
table is **NOT COVERED** by any checkout.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B92 | (falsified) "the title's main thread is blocked in an HLE call we must finish" | all 19 live guest threads sit in idle waits a console also has; the thread inside guest-submitted work is `sceGnmSubmitAndFlipCommandBuffers`, so the title's loop runs | — | closed in (oc) | `work/logs/oc1.log` thread report and `scePthreadCreate` entries |
| B93 | (fixed in oc) `sceKernelUsleep` returned early on a signal | `nanosleep(&ts, NULL)` does not report the remaining time | — | **implemented**: the full duration is now slept | `src/runtime/modules/libkernel.c:445-462` |
| B84 | the profile's listener is not in the fan-out's four records | unchanged | the title's app layer | open | `work/logs/oc1.log` (`0 hit(s) at 0x3af0e0`) |
| B66 | the title frame costs ~37M per-pixel evaluations per flip | one thread ran every full-target and batched quad through the per-pixel loop; the 152 page draws are animated magnified atlas sub-rects, so no geometry-keyed batch path can copy them | the per-pixel loop in `quad_exec_one()`, the row split (`p2_rows_start`) | **implemented** + `unit-tested` (ctest 34/34) + **guest-verified** (title frame 2,209 -> 1,468 ms, heaviest submission 2,109 -> 1,457 ms, same frames) | `[compose-stats]` per-quad 45,984 -> 35,038 ms; 75 s and 115 s A/B pairs with `P2_GPU_ROW_SPLIT=0` |
| B67 | the title frame is 864 ms against a 16.7 ms budget (~37M pixel evaluations) | the software sampler writes every pixel of every draw on two cores; the loop now runs three row parts over two workers and its unit-tint/zero-alpha forms are exact but the work per frame is still whole-frame | the per-pixel loop, the row pool (`p2_rows_start`), and a way to write fewer pixels | **fixed for this pass** (three parts + arithmetic cut), `unit-tested` (ctest 34/34), `guest-verified` (title interval 1,444 -> 844 ms, heaviest 1,434 -> 990 ms) | `the last 16 flips: median 844-864 ms`; `[compose-stats]` per-pixel loop 25,013 draws; `[rows]` no worker failed to start |
| B69 | the title frame is ~830 ms of ~37M per-pixel evaluations and both remaining cheap levers are measured dead | the arithmetic is already exact-forms-only (unit tint, zero alpha), parallelism saturates at three row parts on two cores, an opaque store saves an L1 hit, and a fourth part adds handoff | B67 | **open**, measured | title median 817.5-868.5 ms over four runs; opaque store 861.2 ms and four parts 845.7 ms, both reverted |
| B70 | the software composer cannot reach 60 fps at the title's pixel count | 37M px/frame is 18 screens of overdraw; the same loop stand-alone reaches 78.2 Mpx/s (bilinear) and 1,573.8 Mpx/s (1:1 point) on this 2-core host, so 37M filtered px is 473 ms and even 37M point px is 23.5 ms against a 16.6 ms budget. The shipped loop (44.6 Mpx/s) is already at 57-62 % of its bilinear ceiling | B66, B67, B69 | **open, decided**: composer is the correctness oracle, not the 60 fps path; no further micro-optimisation, no coverage pre-pass (a perfect one still leaves ~26 ms/frame) | stand-alone ceiling table in the (oi) BOOTLOG entry; composer 829 ms / 37M px from (oh) |
| B71 | the vendored `gpu/` Vulkan path does not draw the guest's real shaders yet | **closed (on)**: the CP PM4 walk follows the runtime's guards, so real SH program addresses resolve and the guest VS/PS blobs translate. **closed (oq)**: the pixel program's MIMG `srsrc`/`ssamp` bind the guest T#/S#, and Display2DThin RGBA8 plus Thin1DThin BC3 surfaces detile and sample. **closed (or)**: packet framing is one `Pm4Walker`; the captured DCB word at 621 (`0xC0012D00`) is inline data, because its first payload `0xC0017900` is a `SET_UCONFIG_REG` header and its second payload `0x242` is that packet's register, with the following word `0x4` as its value. The walker skips the data word, decodes `SET_UCONFIG 0x242=4` and `SET_CONTEXT 0x102=0xA`, and no longer reports the ~20 `attribute V#0` or 6-8 `DRAW_INDEX_AUTO` refusals. **closed (os)**: the vertex transform's S_BUFFER_LOAD_DWORDX4 reads a 16-float UBO at set 0 binding 0 (member Offset = dword*4) filled from the draw's V# at SH 0x54; the module cache key is program bytes + stage + vertex components + fetch body, so constant values no longer compile a module. The real run dropped from 11,996 translated programs to 3 (one VS, two genuinely different PS) with 23,991 cache hits; no V#/DRAW/tiling refusal. **closed (ot)**: a fragment SGPR read of s0..s15 (SH 0x0c..0x1b) lazily reads member N of a second 16-float UBO at set 0 binding 2 (Offset = N*4), filled per draw; the module cache still excludes both constant blocks, and a cache hit with a non-zero pixel mask and no block is refused by SGPR, SH register and supplied count. The real run stayed at 3 modules (24,311 hits); the two-draw pixel test uses one module and renders red 255 then 64. **closed (ou)**: `TranslatedDraw` carries the guest's `VGT_PRIMITIVE_TYPE`; 4 maps to a triangle list and 6 to a triangle strip in the pipeline key, and any other value is refused by number. The old path always used a triangle list, so a four-index strip drew half its quad and the 320x200 readback reported 32,000 of 64,000 pixels. The real run now draws the full 64,000 pixels, 61,569 within 8 of the source, mean 6.97, still 3 modules / 24,227 hits. The presenter still read the software composed page: at flip 200 the translated target is one white colour, so it is not the title and was not substituted. **closed (ow)**: the presenter copies the presented buffer's translated target 1:1 into the registered scanout buffer at 1920x1080 (R/B swap, alias cleared, fail-closed on missing target or extent mismatch). | B67, PM4 framing, guest PM4 decode | **partial**: real textured draws execute and the full 320x200 target matches the source (64,000 drawn, 0 clear; Y-flipped mean max-channel difference 6.97, 61,569/64,000 within 8). **closed (ov)**: translated draws render the title chain through named targets, target sampling, blend and the guest viewport; at flip 450 the translated target 0x1fc768000 is the title (543 quantised colours, 100.0 % lit) and the presenter still reads the software page; B63's leading cell is never submitted. **closed (ow)**: the presenter reads the translated Vulkan flip target: at `sceVideoOutSubmitFlip` the presented buffer's named target (key `(addr >> 8) << 8`) is copied 1:1 into the registered 1920x1080 buffer when its extent matches (B8G8R8A8 -> R,G,B,A swap, alias cleared, fail-closed otherwise, `P2_GPU_PRESENT=0` disables). Final-binary guest run at flip 450: 7 of 8 frames are the Vulkan title, median 1,340 colours, 100.0 % lit, colour_ratio 0.984 against the reference (software 0.780). Remaining: unsupported tile modes/formats outside linear 8/31, Display2DThin 10 RGBA8 and Thin1DThin 13 BC3 still fail closed with the tiling/format named; wider GCN encodings remain refused by name/encoding/dword; the translated title runs at 8.64 flips/s (median 115.8 ms) at 1920x1080 against 60 fps. | `ctest` 40/40; `tests/test_pm4_walk.cpp` replays the captured dwords 621-634 and asserts the SET_UCONFIG/SET_CONTEXT offsets, the skipped data word and that a genuine type-0 write still decodes; `tests/test_shader_cache.cpp` compiles one module for two VS constant sets and one for two PS constant sets, checks VS binding 0 / PS binding 2 and 16 member offsets, and refuses dword 16 or a missing block by name; `tests/test_gnm_hle.c` drives two pixel-constant draws through one module; `tests/test_guest_texture.cpp`, `tests/test_gpu_stream.c` unchanged and green; real run: 3 modules from 24,227 cache hits, 0 `attribute V#`, 0 `DRAW_INDEX_AUTO`, 0 linear-RGBA8, 0 `tiling_index`, 3/3 spirv-val, 64,000 drawn pixels; readback compared to `.src.ppm` (BOOTLOG (ou)); (ow): `tests/test_gnm_hle.c:1090-1125` target-A extent/readback by key and refusals, presenter log `[hle] flip #1: presented the translated target 0x1fb160000 (1920x1080)`, 8 flipped 1920x1080 frames (7 title, median 1,340 colours, ratio 0.984) at exit 0 (BOOTLOG (ow)) |
| B68 | the presenting-span flip rate cannot read 9/s while the title is 1.16 flips/s | the span averages a ~9 flips/s loading phase with the title; the title would need a ~111 ms frame, i.e. ~8x less work | B67 | **open**, measured | `the last 16 flips: median 864.3 ms (1.16 flips/s)` against `flips: 5.5/s over the presenting span` |
| B65 | the pump gate bit is never set | unchanged | B84 | open | `work/logs/oc1.log` |

## (ob) the 0x6b93d0 wait and the second NP delivery point

**Pattern.** `python3 tools/ref_search.py 'KernelWaitEventFlag wait mode clear'`,
`'sceAudioOutOutputs queue depth'`. Wait-mode constants: shadPS4 `src/core/libraries/kernel/threads/event_flag.cpp:24-25`,
RyGT `core/libs/prx/libkernel/EventFlag/src/EventFlag.cpp:27-28` - the port matches, so no defect there.
NP callback delivery: shadPS4 `src/core/libraries/np/np_manager.cpp:1176-1189`, RyGT
`core/libs/prx/libSceNpManager/Export.cpp:225`. The Wwise `AkEvent` producer is **NOT COVERED**.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B90 | (falsified) "the title's main thread waits at guest 0x6b93d0" | that address is inside the Wwise event thread: entry `0x406b9390`, waiting on `sceKernelCreateEventFlag("AkEvent") -> handle 1` with a NULL timeout | — | closed in (ob) | `work/logs/ob1.log` (thread create line, create lines, wait line) |
| B91 | (fixed in ob) an NP state change is invisible to a gated frame thread | (nz) delivered only from the frame-thread status read | — | **implemented, not guest-verified**: the notification thread is now a second delivery point | `src/runtime/modules/libsystemservice.c:341-353`; `work/logs/ob2.log` (deliveries, 0 hits at 0x3af0e0) |
| B84 | the profile's listener is not in the fan-out's four records | unchanged | the title's app layer | open | `work/logs/ob2.log` (`0 hit(s) at 0x3af0e0`) |
| B88 | the title's app/UI layer never runs | unchanged | the message that would start it | open | `work/logs/ob3.log` (`0 hit(s) at 0x14030`) |

## (oa) NP registration delivery and the title's app layer

**Pattern.** `python3 tools/ref_search.py 'sceNpRegisterStateCallback delivery'`,
`'user service event type login'`. Delivery: shadPS4 `src/core/libraries/np/np_manager.cpp:1176-1189`, RyGT
`core/libs/prx/libSceNpManager/Export.cpp:225`. Login event type 0: shadPS4/RyGT
`src/core/libraries/system/userservice.h:50-53`. The title's app-layer registration is **NOT COVERED**.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B87 | (fixed in nzo) a late NP registration never hears the state | the port delivered only on a change; a second user never produces one | — | **implemented + guest-verified**: the registering thread now receives the current state | `work/logs/nzo1.log` (`delivers the current state to the new registration`) |
| B84 | NP state never reaches the profile | unchanged: the fan-out's four records do not include the profile's arm | the title's app-layer registration | open | `work/logs/nzo2.log` (`0 hit(s) at 0x3af0e0`) |
| B88 | the title's app/UI layer never runs | all seven `0x403b0450` callers and both `0x403af313`/`0x403af33c` writers are `0 hit(s)`; no HLE export mis-returns, so the loop is the title's own | the message that would start it | open, **no port answer at fault** | `work/logs/nzo-w*.log`, `nzo-b3af3*.log`, `emu_debug.py` output |
| B89 | (closed) the six `+0x58` stores as registries | two are entered and are class-init/state-machine stores; four never run | — | closed in (oa) | `work/logs/nzo-3cf01.log`, `nzo-45467.log` |

## (nz) the NP callback's delivery thread and the title's listener registry

**Pattern.** `python3 tools/ref_search.py 'sceNpCheckCallback delivery thread'`,
`'np state callback listener vector'`. Delivery thread: shadPS4 `src/core/libraries/np/np_manager.cpp:1176-1189`
(callback invoked by the manager, not by the poll), RyGT `core/libs/prx/libSceNpManager/Export.cpp:225`.
The title's listener registry (0x30-byte records between `+0x50` and `+0x58`) is **NOT COVERED**. Nothing copied.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B84 | NP state never reaches the profile | the title's fan-out `0x4039de50` walks four records (`[userdata+0x50]..[+0x58]`, 0x30 bytes each) and calls their `+0x28` slot, but the profile's per-user arm `0x403af0e0` is not among them | the title's own profile-listener registration in `0x4033c000..0x4035b000` | open, **profile listener absent** | `work/logs/nz7.log` (`rbx=0x4` at `0x4039de86`), `nz5.log` (`0 hit(s) at 0x3af0e0`) |
| B85 | (fixed in nz) delivery nested in the title's own NP poll | the port delivered the state callback inside `sceNpCheckCallback`; the reference delivers it from the manager's thread | — | **implemented + guest-verified**: wrapper still entered, now from the frame thread | `work/logs/nz3.log` (`code count 2 at 0x4039de50`), `nz4.log` (80 s, exit 0) |
| B86 | 134 slot-0x68 call sites | narrowing to the 3 functions that also touch `+0xb4`/profile code leaves only `0x402ad6a0`, a scene node's `Update(dt)`; the live body passes a float in `xmm0` | — | closed in (nz): not the profile's start | `work/logs/nz1.log`, disassembly `0x402ad6a0..0x402ad774` |
| B65 | no press reaches a screen | unchanged: the pump gate bit 0 is never set | B84 | open | `work/logs/nz4.log` (`0 hit(s) at 0x14030`) |

## (ny) the profile's slots are populated; the dead dispatch is guest code

**Pattern.** `python3 tools/ref_search.py 'profile start virtual dispatch'`,
`'sceNpCheckCallback state delivery'`. The start-virtual dispatcher is **NOT COVERED** by any of the 21
checkouts. State delivery: shadPS4 `src/core/libraries/np/np_manager.cpp:1176-1189`, RyGT
`core/libs/prx/libSceNpManager/Export.cpp:225`. Nothing copied.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B65 | no press reaches a screen | the profile's start virtual `0x403b0f40` (slot `+0x68` of vtable `0x40c3b540`) is never dispatched; the vtable is correctly populated, so this is not a port vtable defect | the guest code that should call slot `+0x68` | open, **dispatch is guest-side** | `work/logs/ny1.log` (live slot dump), `ny6.log` (`0 hit(s) at 0x14030`) |
| B82 | (pass premise) "the port installs a wrong vtable slot/object pointer" | falsified: all 34 dumped slots hold the intended addresses | — | closed in (ny) | `[slots] +0x60/+0x68/+0x80` dump in the (ny) BOOTLOG entry |
| B83 | (experiment) NP delivery ordering | holding the first delivery until after start-up (`P2_NP_FIRST_MS`) changed nothing (`0 hit(s) at 0x3af147`), so it was reverted | — | closed in (ny) | `work/logs/ny4.log`, `ny5.log` |
| B63 | every text run loses its first cell | unchanged (ll) | the guest's own glyph list | open | `work/logs/lk3.log`, `ll2.log` |

## (nx) the lifecycle word is 3 already, and the state mirror is a dead virtual

**Pattern.** `python3 tools/ref_search.py 'app lifecycle state foreground'`,
`'sceSystemServiceGetStatus event_num'`. No checkout models a PS4 app-lifecycle object or the word at
`[[0x40d1d5a8]+0x10]+0x1e0`; shadPS4 has none. Status field itself: shadPS4
`src/core/libraries/system/systemservice.cpp:1922-1925`. **NOT COVERED** for the lifecycle producer.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B65 | no press reaches a screen | the profile state mirror `0x403af2d0` is a virtual with zero callers and is never dispatched; the word it branches on is already 3, so the branch is not the gate | its owning vtable and the dispatcher that should call it | open, **corrected in (nx)** | `work/logs/nx1.log` (`-> +0x1e0=3`), `nx2.log` (`ret=0x40447cad`) |
| B81 | (nw) "the updater waits for a word nothing writes" | falsified: the word is 3 at the first frame | — | closed in (nx) | `[lifecycle] ... -> +0x1e0=3` |
| B63 | every text run loses its first cell | unchanged (ll) | the guest's own glyph list | open | `work/logs/lk3.log`, `ll2.log` |

## (nw) the three audits, and the writers of the profile request flag

**Pattern.** `python3 tools/ref_search.py 'PlusEventCallback'`. Hits: shadPS4
`src/core/libraries/np/np_manager.cpp:1072-1189` (stores the callback, never invokes it), RyGT
`core/libs/prx/libSceNpManager/Export.cpp:225`, Ryty `:180`, Kyty `src/emulator/src/Network.cpp:1554`, bbport
`src/runtime_services.c:430`, GPCS4 `SceNpManager/sce_npmanager.h:71`, ChonkyStation4
`OS/Libraries/SceNpManager/SceNpManager.cpp:47`. **NOT COVERED** by EmuFive, OrbisGL, PopCapFramework, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, uplift, vulkan-ps4.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B65 | no press reaches a screen | `[profile+0xb4]` has four writers (`0x403b0450`, `0x403af147`, `0x403af313`, `0x403af33c`), all behind the profile state updater `0x403af2d0`, which needs `[[0x40d1d5a8]+0x10]+0x1e0 == 3`; no code in the image writes 3 there; the app's only message post `0x4000a550` has one caller inside the gated body | the app lifecycle word, written from a register by code not yet found | open, **guest-side deadlock, audits (a)(b)(c) empty** | `work/logs/nw1.log` (`0 hit(s) at 0x3af2d0`), `nw2.log` (listener vtables), `nv4.log` (`0 hit(s) at 0x3b0450`) |
| B78 | (audit) another `+0xb4` producer outside the pump | three extra writers exist but all are downstream of `0x403af2d0` | — | closed in (nw) | segment-wide store scan in the (nw) BOOTLOG entry |
| B79 | (audit) listener at the fan-out reaching `0x403b0450` | two listeners, vtable `0x40c17200`, neither reaches it | — | closed in (nw) | `work/logs/nw2.log`, `nv4.log` |
| B80 | (audit) another way into the pump | `0x4000a550` one caller; `0x4039def0` loop is a stub + 100 ms sleep | — | closed in (nw) | (nw) BOOTLOG entry |
| B63 | every text run loses its first cell | unchanged (ll) | the guest's own glyph list | open | `work/logs/lk3.log`, `ll2.log` |

## (nu) the pump's gate is a profile flag; the event queue is real now

**Pattern.** `python3 tools/ref_search.py 'system service event queue'`, `'event_num GetStatus'`,
`'post first message app launch'`. Coverage: the event queue and `event_num` — shadPS4
`src/core/libraries/system/systemservice.cpp:19-20` (the queue), `:1922-1925` (`event_num` = size),
`:2171-2187` (the drain), `:2679-2682` (`PushSystemServiceEvent`), and the type list in
`src/core/libraries/system/systemservice.h:98-121`; RyGT `core/libs/prx/libSceSystemService/Export.cpp:158-163`
(always `NO_EVENT`). The "which guest code posts the first message" pattern is **NOT COVERED** by all 21
checkouts. The queue shape was re-implemented from shadPS4's semantics with attribution; no code copied.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B65 | no press reaches a screen | the update body is gated on `bit 0` of `[app+0x58]+0xb0` (`0x40849c40`); the bit is set by the thread `0x403b0ea0` (`"Running GetNetworkPrivlegesThread()"`), created at `0x403afa6e` only when `0x403b0450` has set `[profile+0xb4]`, and all seven call sites of `0x403b0450` are message handlers | the first message, which no guest path produces before the pump | open, **hard blocker for the user** | `work/logs/nu5.log` (`+0xb0=0x00`), `nu8.log` (`0 hit(s) at guest 0x14030`) |
| B77 | the guest's event drain never ran, so no listener ever heard anything | `sceSystemServiceGetStatus` hard-coded `event_num` = 0 and the port had no queue | — | **closed in (nu)** | `nu8.log`: `event_num=1`, `type 0x10000005 delivered`, `type 0x10000000 delivered` |
| B63 | every text run loses its first cell | unchanged (ll) | the guest's own glyph list | open | `work/logs/lk3.log`, `ll2.log` |

## (nt) the pump never executes, and the four device-path candidates

**Pattern.** `python3 tools/ref_search.py 'sceSystemServiceReceiveEvent event queue'`,
`'scePadReadState connected timestamp'`, `'message pump post notify app'`. Coverage: event delivery — shadPS4
`src/core/libraries/system/systemservice.cpp:2171-2187`, RyGT `core/libs/prx/libSceSystemService/Export.cpp:158-163`
(both empty by default); pad read state — shadPS4 `pad.h:182-198`, RyGT `libScePad/Export.cpp:377`;
pump/notify — **NOT COVERED** by all 21 checkouts. Nothing was copied.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B65 | no press reaches a screen | the App pump `0x40014030` is **never entered** (`0 hit(s)`), and it is entered only with a pending message; the container's three `NewButtonDevice` pending bytes stay 0, the fan-out fired once for an object outside the container, and `[profile+0xb4]` has no other writer | the guest's own message posting; port answers on the device path are all complete | open, **next blocker**, four candidates closed | `work/logs/nt1.log` (`0 hit(s) at guest 0x14030`), `work/logs/ns1.log`, `work/logs/ns4.log` |
| B74 | (candidate) pad exports missing | none missing | — | closed in (nt) | `P2_IMPORT_TRACE=libScePad` -> `missing: none` |
| B75 | (candidate) incomplete pad read state | none: `connected`/`timestamp`/`connectedCount` are written | — | closed in (nt) | `src/runtime/modules/libpad.c:369-371`, shadPS4 `pad.h:182-198` |
| B76 | (candidate) refused guest thread | 20 creates, all successful | — | closed in (nt) | `work/logs/nt1.log` thread table |
| B63 | every text run loses its first cell | unchanged (ll) | the guest's own glyph list | open | `work/logs/lk3.log`, `ll2.log` |

## (ns) the ring's owners are `NewButtonDevice`, and the fan-out's one invocation

**Pattern.** `python3 tools/ref_search.py 'listener notify ready flag'`, `'scePadReadState timestamp
connected'`, `'button device dispatch pad input'`. Coverage: listener/notify — **NOT COVERED** by all 21
checkouts (RyGT included); pad read state — shadPS4 `src/core/libraries/pad/pad.h:182-198` (the
`OrbisPadData` layout, `connected` then `timestamp`) and RyGT `core/libs/prx/libScePad/Export.cpp:377`
(`data->timestamp = Pad::ReadState(0).timestamp`). Nothing was copied.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B65 | the App pump stays shut, so no press reaches a screen | **re-stated in (ns)**: the container the handler walks is a **button-device list**. Each of the three nodes carries a `NewButtonDevice` owner and a payload whose first byte is that device's pending-input flag; the flag is written only by the guest's own dispatch, and the listener fan-out (`0x402e3180`) fired once in 95 s for an object outside the ring, so it cannot be their writer | the guest's device dispatch; no port-supplied answer is consulted | open, **next blocker**, container identified | `work/logs/ns3.log` (three `owners: ... "15NewButtonDevice"`), `work/logs/ns1.log` (fan-out: 1 hit, `rdi=0x5620efc6f910`), `work/logs/ns4.log` (`0x403b0450` 0 hits) |
| B73 | the ring probe could not name what a node was | it printed only the node's words, not its owner class | none | **fixed in (ns)**, guest-verified | `src/runtime/modules/libgnmdriver.c`; `work/logs/ns3.log` (`+0x38 ... "15NewButtonDevice"`) |
| B63 | every text run loses its first cell | unchanged (ll) | the guest's own glyph list | open | `work/logs/lk3.log`, `ll2.log` |

## (nr) RyGT joins the sweep, and the four missing NpManager imports

**Pattern.** `python3 tools/ref_search.py 'sceSaveDataDirNameSearch'`,
`'sceNpGetState signed in'`, `'listener notify ready flag'`. Coverage: save-data search — ChonkyStation4
`OS/Libraries/SceSaveData/SceSaveData.cpp:197`, GPCS4 `SceModules/SceSaveData/sce_savedata_export.cpp:12`,
RyGT `core/libs/prx/libSceSaveData.native/Export.cpp:298`, Ryty `:264`. `sceNpGetState signed in` and
`listener notify ready flag` — **NOT COVERED** by all 21 checkouts (RyGT included). The four NIDs were named
from GPCS4 and answered from RyGT `core/libs/prx/libSceNpManager/Export.cpp`; nothing was copied.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B72 | `sceNpNotifyPlusFeature` (`0x19AC6BA7711663F3`), `sceNpSetContentRestriction` (`0x036090DE4812A294`), `sceNpUnregisterPlusEventCallback` (`0xC558AA25D0E02A5D`) and `sceNpUnregisterStateCallback` (`0x9A38D35E1F8D1D66`) were MISSING, so they answered 0 without clearing the port's stored callbacks | the exports were never registered | none | **implemented in (nr)**; import resolution guest-verified, bodies not guest-exercised (0 calls in `work/logs/nr1.log`) | `src/runtime/modules/libnpmanager.c`; `P2_IMPORT_TRACE=libSceNpManager` -> `missing: none` |
| B65 | the App pump stays shut, so no press reaches a screen | unchanged from (np): the ready byte is set only by the guest's listener fan-out | the listener owners | open, **next blocker** | `work/logs/nr1.log` (`profile+0xb0=0 +0xb4=0`) |
| B63 | every text run loses its first cell | unchanged (ll) | the guest's own glyph list | open | `work/logs/lk3.log`, `ll2.log` |

## (nq) the `_Stderr` data import, and the button test

**Pattern.** `python3 tools/ref_search.py '_Stderr FILE stderr data export libc'`,
`'Need_sceLibc libc data symbol'` and `'data import thunk pointer variable relocation'`. The first reports
GPCS4 `SceModules/SceLibc/sce_libc_export.cpp:23` (`{ 0x1FC029ACA799B4D8, "_Stderr" }`) and
`sce_libc.h:60`; the other two report **NOT COVERED**. Nothing was copied: the port publishes the host's own
`stderr` in its existing data-export table.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B71 | `_Stderr` (NID `0x1FC029ACA799B4D8`) kept a 16-byte call thunk, so a guest stdio call on stderr would pass the runtime a pointer to code instead of a `FILE*` | the import was never registered as a data export | none | **fixed in (nq)**, guest-verified | `src/runtime/modules/libc.c`; `work/logs/nq1.log` (`1042 ... 8 left a thunk`) vs `work/logs/nq2.log` (`1043 ... 7 left a thunk` plus the `[reloc] ... -> host object` line) |
| B65 | the App pump stays shut, so no press reaches a screen | unchanged from (np): the ready byte is set only by the guest's listener fan-out; the CROSS test shows the button is not the cause (`0 hit(s) at guest 0x2f7d80`) | the listener owners | open, **next blocker** | `work/logs/nq1.log` (CROSS run: 0 hits), `work/logs/nq3.log` (`profile+0xb0=0 +0xb4=0`) |
| B63 | every text run loses its first cell | unchanged (ll) | the guest's own glyph list | open | `work/logs/lk3.log`, `ll2.log` |

## (np) the ready setters, measured with the probe armed

**Pattern.** `python3 tools/ref_search.py 'listener notification dispatch callback vector'`,
`'sceKernelWaitEventFlag event flag clear 0x12'` and `'message ready flag set from notification'`. All three
report **NOT COVERED** for this chain: the listener fan-out at `0x402e3180` is engine code, and no checkout
carries it. Nothing was copied.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B65 | the App pump stays shut, so no press reaches a screen | the ready byte is set only by the guest's listener fan-out (`0x402e31bf: call *0x28(%rdi)`, guard `0x402e318d: cmpb $0x0,0x129(%r14)`), which ran **once** in 95 s and for an object outside the ring; the ring's three payloads (`code -1/0/1`) stay at ready 0, so `0x402f7d80` never runs | the listener owners; no port-supplied answer is consulted | open, **next blocker**, producer measured with the armed setter | `work/logs/nn1.log:15273` (1 hit, `ret=0x402e31c2`), `:119425` (summary); `work/logs/nn4.log` (three payloads, ready 0); `work/logs/nn2.log` (eight-word payload dumps) |
| B70 | `host_fs_for`'s miss path cannot log | it runs with the guest's FS installed, so a `fprintf` there crashes the run (`exit=139`) | none | reported, not a defect | `work/logs/nn3.log` (`run=139`), reverted before the final build |
| B69 | the ring probe read the container wrongly | fixed in (nm) | none | **fixed in (nm)**, guest-verified | `work/logs/lr4.log` |
| B63 | every text run loses its first cell | unchanged (ll) | the guest's own glyph list | open | `work/logs/lk3.log`, `ll2.log` |

## (nm) the parent ring's ready flag, and the corrected image scan

**Pattern.** `python3 tools/ref_search.py 'message queue ready flag dispatch result code'`,
`'sceSaveDataDirNameSearch savedata dir mount micro'` and `'screen state controller message enqueue'`.
The first is **NOT COVERED** by all 20 checkouts; the other two report no hit that names this chain, so
the predicate was read from the image (`tools/disasm_range.py`) and the save-data answer from
`shadPS4 savedata.cpp:807-830`, which the port already matches.

**Image scan note.** `analysis/eboot.elf` keeps the guest image at `0x40000000 + ELF vaddr`, and segment 0
starts at file offset `0x270`; a scan that treats a guest address as a file offset finds nothing (it did, in
this pass's first attempt). Every scan in this entry translates through the program headers.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B65 | the App pump stays shut, so no press reaches a screen | the parent ring holds three nodes with result codes `-1`, `0`, `1` (no `3`), and the handler dispatches a node only when the first byte of its payload object is 1 (`0x402f7360 -> 0x403630e0: mov (%rdi),%al`); that byte is 0 for all three at the press, so `0x402f7d80` never runs and `[profile+0xb4]` stays 0 | the guest's own completions set the byte (48 callers of `0x403630d0`); no port-supplied answer feeds it | open, **next blocker**, consumer and container fully measured | `work/logs/lr4.log`: `ring node 0/1/2 ... code(+0x20)=-1/0/1 ... ready=0`; `work/logs/lq2.log:15626` (save-data search, correct answer) |
| B69 | the `[frontmgr]` probe read the container as a list with a head at `+0x50` and a size at `+0x60`, and a once-only dump caught an empty ring | the container is a node ring whose sentinel is the object at `[parent+0x58]`; the probe now follows the guest's own walk and reprints when the ring changes | none | **fixed in (nm)**, guest-verified | `src/runtime/modules/libgnmdriver.c`; `work/logs/lr4.log` (3 nodes, codes -1/0/1, ready=0); `work/logs/lr2.log` (the empty-ring artefact) |
| B63 | every text run loses its first cell | unchanged (ll) | the guest's own glyph list | open | `work/logs/lk3.log`, `ll2.log` |

## (lq) the parent queue node's result code, and process time

**Pattern.** `python3 tools/ref_search.py 'sceKernelGetProcessTime process time microseconds'`,
`'node result code message dispatch -1 0xffffffff'` and `'sceKernelGetProcessTimeCounter start nanos'`.
The first reports **NOT COVERED** by all 20 checkouts; the other two report no hit that names this chain.
The port used `third_party/refs/Ryty/core/libs/prx/libkernel/Time/Time.cpp:143-153` as the reference for
the answer (monotonic minus process start), copied as a shape, not as code. `shadPS4` and `KytyPlus` carry
no `sceKernelGetProcessTime` implementation in the checkouts.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B65 | the App pump stays shut, so no press reaches a screen | **corrected in (lq)**: the parent queue is not empty and its head is not null. The ring's one node carries result code `0xFFFFFFFF` at `node+0x20`, so `0x402f73f1: cmp $0x4,%ebx; ja 0x402f7453` skips the table and the profile job `0x402f7d80` never runs; `[profile+0xb4]` stays 0 | the producer that should write code 3 into a queued node; no port-supplied value feeds it today | open, **next blocker**, consumer fully measured | `work/logs/lp4.log:15613` (node dump: `q: 562f7e7c38b0 562f7e4c96b0 562f7e7c38b0 0 ffffffff ffffffff ...`), `work/logs/lq2.log` (`profile+0xb0=0 +0xb4=0 +0xbc=2 +0x30=0x0`) |
| B68 | `sceKernelGetProcessTime` answered time since the machine booted | raw `CLOCK_MONOTONIC`; the API means microseconds since the process started | none | **fixed in (lq)**, guest-verified | `src/runtime/modules/libkernel.c`; `work/logs/lq2.log`: `call #1 answers 0.000 s`, `call #10000 answers 13.956 s`; reference `Ryty Time.cpp:143` |
| B63 | every text run loses its first cell | unchanged (ll) | the guest's own glyph list | open | `work/logs/lk3.log`, `ll2.log` |

## (lp) the dispatcher of the profile job body, and the last missing SystemService export

**Pattern.** `python3 tools/ref_search.py 'job queue dispatch message node result code screen'`,
`'sceSystemServiceShowDisplaySafeAreaSettings safe area'` and `'profile job posted message queue'`. The
first two are **NOT COVERED** by all 20 checkouts; the third reports no hit that names this chain. Nothing
was copied.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B65 | the App pump stays shut, so no press reaches a screen | the profile job body `0x402f7d80` never runs, and it has exactly one reference in the image: the call at `0x402f7444`, which the parent screen's message handler `0x402f7130` reaches only through the five-entry table `0x402f77f4` when a walked node's result code (`node+0x20`) is 3. The handler runs (8 hits), but the walk starts from `[parent+0x50]`, which is 0 while `[parent+0x60]` reads 6, so no node is dispatched | the guest's own screen controller builds and walks that list; nothing on the path is port-supplied | open, **next blocker**, dispatcher measured | `work/logs/lp1.log:15635-15637`, `:134495`; `work/logs/lp2.log:1070` (break armed), `:15626` (save-data search), `:15681` (queue head 0, size 6); `work/logs/lp4.log` (`profile+0xb0=0 +0xb4=0 +0xbc=2 +0x30=0x0`) |
| B67 | `sceSystemServiceShowDisplaySafeAreaSettings` answered through the unimplemented-import path | the export was never registered | none | **implemented**, not guest-verified (the guest does not call it in the title path) | `src/runtime/modules/libsystemservice.c`; `P2_IMPORT_TRACE=SystemService` -> `missing: none`; 0 calls in `work/logs/lp4.log` |
| B63 | every text run loses its first cell | unchanged (ll) | the guest's own glyph list | open | `work/logs/lk3.log`, `ll2.log` |

## (lo) test alignment for the sign-in transition

**Pattern.** `python3 tools/ref_search.py 'sceNpCheckCallback state callback signed in transition'` -
**NOT COVERED** by all 20 checkouts. Nothing was copied.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B66 | the NP state was a constant | unchanged from (ln); closed by the transition model and its test | none | **implemented, unit-tested, guest-verified** | `tests/test_np.c` (`P2_NP_SIGNIN_MS=0` for the request answers), `work/logs/ln3.log:1611`, `:4457` |
| B65 | the App pump stays shut | unchanged from (ln): `profile+0xb4` is never requested and the job body `0x402f7d80` never runs | the guest's own job queue | open, **next blocker** | `work/logs/ln3.log:15716`, `:102172` |

## (ln) the pump gate's predicate: `+0xb4` is never requested

**Pattern.** `python3 tools/ref_search.py 'sceNpCheckCallback state callback delivery signed in gate'`,
`'network privileges thread profile job post'` and `'screen switch state table result code 0x48'` -
**NOT COVERED** by all 20 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty,
bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu,
peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4). Nothing was copied.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B65 | a press reaches the controller and the switch, but no screen sees it | `OrbisProfileData+0xb4` (the network-privileges *request* flag) is never set, so the thread `0x403b0ea0` never starts, so `0x403b1470` never runs and `+0xb0` bit 0 is never set, so the App pump `0x40014030` stays shut. The only writer is the setter `0x403b0450`; the profile-path call site `0x402f7e37` is inside the job body `0x402f7d80`, which never runs (0 hits, trap verified in force) | whatever posts the job `0x402f7d80` - guest engine code; no port-supplied value sets `+0xb4` | open, **next blocker** | `work/logs/ln3.log:15716` (`profile+0xb0=0 +0xb4=0 +0xbc=2 +0x30=0x0`), `:102172` (0 hits at `0x2f7d80`), `work/logs/ln2.log` (0 hits at `0x3afa6e`) |
| B66 | the NP state was a constant, so the guest's per-user apply never saw a sign-in transition | the port delivered SignedIn once, from the first poll; the app's apply `0x403aef20` reacts to a *change* of state | none | **implemented + guest-verified**: state 1 then state 2 delivered, `profile+0xbc=2` | `src/runtime/modules/libnpmanager.c`, `work/logs/ln3.log:1611`, `:4457`, `:15716` |
| B63 | every text run loses its first cell | unchanged (ll) | the guest's own glyph list | open | `work/logs/lk3.log`, `ll2.log` |

## (lm) the pad poll that was never dead, and the pump gate behind it

**Pattern.** `python3 tools/ref_search.py 'sceNpCheckCallback state callback delivery signed in gate'`,
`'scePadReadState pad poll frame input thread'` and `'screen switch state table result code 0x48'` -
**NOT COVERED** by all 20 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty,
bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu,
peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4). The state table is this image's own code.
Nothing was copied.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B64 | "the guest never polls the pad" | **withdrawn: it was an instrumentation artefact.** A plain 95 s run opens handle 1, reads the pad 881 times (20.3/s) and reads a pressed Cross (`0x4000`); the (ll) runs broke on hot guest addresses, which stalled the title so the poll never ran | none | **guest-verified**: pad open, poll, press delivery | `work/logs/lm4.log:1610`, `:1721`, `:15589`, `:15690` (summary) |
| B65 | a press reaches the controller and the switch, but no screen sees it | the App update skips its message pump `0x40014030` while `[profile+0xb0]&1` is 0 (`0x40003111 je 0x40003253`); that bit is set only by the guest's profile refresh `0x403b1460` through `sceNpCheckNpAvailability`, and the guest calls no NP request API at all. Repeating the signed-in state (`P2_NP_REDELIVER`, 60 deliveries) did not make the guest run the refresh | the guest's own profile refresh; nothing this port supplies was measured to feed it | open, **next blocker**; state 2 is now named (`screen+0x48 in {2,7}`) | `work/logs/lm4.log:15643` (`[pump] ... +0xb0=0x00 pump_gate=0 pump_would=1 wait=screen+0x48 in {2,7}`), `:15644` (state 2), `work/logs/lm2.log`/`lm3.log` (re-delivery had no effect) |
| B63 | every text run loses its first cell | unchanged (ll): the cell is never submitted, and no value this port supplies feeds the decision | the guest's own glyph list | open | `work/logs/lk3.log`, `ll2.log` |

## (ll) the painter census and the malformed-DCB draw loss

**Pattern.** `python3 tools/ref_search.py 'gnm submit command buffers malformed size skip'` and
`'text run first cell small caps layout'` - the submission contract is this port's own
(`docs/MODULES.md`) and no checkout supplies a fix for either item. Nothing was copied.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B63 | every text run loses its first cell | **measured (ll), unchanged and conclusive on the port side: the cell is never submitted, and no value this port supplies feeds the decision.** The (lk) census stands: the 21 glyph positions draw 44 times each, the capital slots (869.5, 1009.5, 1066.5) and the pill's `P` draw **zero times** on any surface, no zero-size quad exists in the text band, every submission is well formed and every Fios read is complete. The painter behind `*+0x88` (`FUN_0083e580`) is the **generic quad path**: it is entered ~80 times per frame in the title (`work/logs/ll2.log`), so a painter-call count cannot separate a text cell from art. The line is centred as the reference line minus the four cells | the guest's own glyph list for a text widget; nothing in the submission, atlas, Fios or draw path drops a cell | open, **next blocker**, no port fix available without a hack | `work/logs/lk3.log` (full census), `work/logs/ll2.log` (painter census), `work/logs/ll3.log`/`ll4.log` (inner-site breaks stall the title) |
| B64 | a malformed DCB silently dropped every later buffer's draws | `gnm_retire()` returned `-1` before the loop reached the buffers after the bad index, so the whole submission's tail was lost with no counter | none | **implemented**, guest-verified as no-regression (the title's submissions are all well formed, so the new line does not fire) | `src/runtime/modules/libgnmdriver.c:16036-16052`, `:16063-16066`; `work/logs/ll5.log` |

## (lk) the leading capitals' census: no draw on any surface

**Pattern.** `python3 tools/ref_search.py 'glyph cache atlas entry per font size missing quad'` and
`'small caps text run drops first character'` - **NOT COVERED** by all 20 checkouts (ChonkyStation4,
EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration,
oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift,
vulkan-ps4). Nothing was copied.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B63 | every text run loses its first cell | **measured (lk), conclusive on the port side: the cell is never submitted.** A full-run census (`P2_GPU_DRAW_SEQ=1-40000`, 21,460 draws, any target) finds the copyright line's 21 glyph positions drawn 44 times each and the capital slots (869.5, 1009.5, 1066.5) and the pill's `P` **zero times** on any surface in any frame; `P2_GPU_DRAW_DEGEN` finds no zero-size quad in the text band; all 1,857 submissions carry `count 1` and return 0; all Fios reads report `want == got`. The laid-out string is the reference's line minus the four capitals and the line is centred accordingly (port 533..741 in 1,280x720, reference 519..757, both centred at 638) | the render list built for a text widget (the stack widget at `0x403bbb7c`, `rbx=0x207ef8b0`) and the string it is built from | open, **next blocker**, no port fix available without a hack | `work/logs/lk3.log` (full census), `work/logs/lk2.log` (degenerate quads), `work/logs/lk1.log` (break at `0x403bbb7c`), `FUN_004453d0`/`FUN_0083e580`/`FUN_003bbac0` decompiled |

## (od) the sampler's filter: no checkout samples a texture on the CPU, the field layout is shadPS4's

**Pattern.** `python3 tools/ref_search.py 'bilinear sampler filter xy_mag_filter'` — **NOT COVERED** by all
21 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT, Ryty, bbport, fpPS4,
liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
resogun-recomp, shadPS4, uplift, vulkan-ps4). Second wording `'AnisoLinear'`:

| Reference | Path:line | What it supplies |
| --- | --- | --- |
| shadPS4 | `src/video_core/amdgpu/resource.h:416` | `Filter::AnisoLinear = 3` in the enum the S# decodes to |
| resogun-recomp | `gpu/shadps4/video_core/amdgpu/resource.h:411` | the same enum, vendored copy |
| RyGT | `renderer/src/video_core/amdgpu/resource.h:409` | the same enum |
| bbport | `gpu/render/raster_textures.cpp:561` | a CPU rasteriser reading `sharp.xy_min_filter` |
| fpPS4 | `tools/gfx6_chip/si_ci_vi_merged_enum.h:6298` | `TEX_XYFilter_AnisoLinear = 0x3` (hardware enum) |
| orbital-qemu | `hw/ps4/liverpool/gca/gfx_7_2_enum.h:3776` | `TEX_XYFilter_AnisoLinear = 0x3` (hardware enum) |

NOT COVERED by: ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, peggle2recomp, uplift, vulkan-ps4.

Third wording `'SamplerResource'` — GPCS4 `GPCS4/Graphics/Gcn/GcnCompilerVectorMemory.cpp:1049`,
Kyty `source/emulator/src/Graphics/Shader.cpp:1233`, RyGT and Ryty `ShaderDiskCache.cpp:84`,
bbport `gpu/shader/resource.h:226`, shadPS4 `tests/stubs/resource_tracking_pass_stub.cpp:169`; all of them
carry the descriptor to a shader compiler, none filters a texel on the CPU.

**What the sweep decided.** The field layout is read from shadPS4's `union Sampler`
(`resource.h:438-472`: `xy_mag_filter` `:462`, `xy_min_filter` `:463`, `Filter` `:412-417`), which is the
same authority `xf_image_decode()` already names for the T#. Nothing was copied: no checkout has a CPU
sample to copy, and the reference's filtering is one hardware instruction per fragment.

| # | Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- | --- |
| B65 | the presented title's cloud layer is blocky where the reference is smooth | `quad_texel()` point-sampled every draw, while the S# the draw binds asks for bilinear (`xy_mag_filter` / `xy_min_filter` = 1 in both words this title uses) | the draw's own S# window, and a replay table that can hold a filtered pixel | **fixed (od)**, `src/runtime/modules/libgnmdriver.c` (`quad_tex_filter_from_draw()`, `quad_texel_linear()`, the byte replay) | A/B on one machine: 7.8 flips/s with the filter against 8.1 with `P2_GPU_FILTER=0`; frame median 1,293 colours at 100.0 % lit; two title frames viewed, smooth against 4x4 blocks |

## (of) row-range parallelism: no checkout splits a raster across rows

### `thread pool parallel raster`

NOT COVERED by all 21 checkouts: ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework,
RyGT, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack,
orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4.

### `render target tile parallel rows`

NOT COVERED by all 21 checkouts, the same list. Every reference that composes pixels hands the work to
a GPU (shadPS4's `video_core/texture_cache/`, bbport's `gpu/render/raster_textures.cpp:561`); none has a
CPU rasteriser to split, so the split is arranged from this runtime's own loop.

**What the sweep decided.** Nothing was copied. The split is a property of `quad_exec_one()`'s own row
loop: disjoint row ranges, no lock in the body, no reduction across rows. The only check on the design
is the measured A/B (title frame 2,209.1 -> 1,468.1 ms, `P2_GPU_ROW_SPLIT=0` against the default).

## (og) the per-pixel arithmetic and the row pool: no checkout has a CPU blend loop

### `skip transparent pixel blend`

NOT COVERED by all 21 checkouts: ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT,
Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu,
peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4.

### `premultiplied alpha zero skip`

NOT COVERED by all 21 checkouts, the same list. Every reference hands blending to the GPU; none has a CPU
pixel loop whose zero-alpha store could be skipped, so both changes are this runtime's own and nothing was
copied.

## (oh) -O3 on the per-pixel file: no checkout has a CPU rasteriser to tune

### `loop unroll vectorize software rasterizer`

NOT COVERED by all 21 checkouts: ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT,
Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu,
peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4. Nothing copied; the flags are a property of
this file's own loop.

## (oi) the per-pixel ceiling and the first Vulkan frame: no checkout has an offscreen readback harness

### `offscreen framebuffer readback headless vulkan`

NOT COVERED by all 20 checkouts: ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT,
Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu,
peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4.

**What the sweep decided.** Nothing was copied. Every reference renders to a swapchain for a window; none
has a headless offscreen target whose bytes are read back and graded. The new target and readback are
Vulkan API plumbing in `gpu/p2gpu.cpp`, and the ceiling measurement is this runtime's own loop compiled
stand-alone. The next step's translator is the one place shadPS4's backend is the reference to port, not
its offscreen harness.

## (oj) the first indexed draw: no checkout has a draw harness to copy

### `vkCmdDrawIndexed vertex input pipeline spirv`

NOT COVERED by all 20 checkouts: ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT,
Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu,
peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4.

**What the sweep decided.** Nothing was copied. The builder fix was made against the SPIR-V grammar,
not against a checkout; the pipeline and `vkCmdDrawIndexed` wiring are Vulkan API calls in
`gpu/renderer.cpp`. The bootstrap shaders are hand-built until shadPS4's GCN-to-SPIR-V backend is
ported into `gpu/shader_translator.cpp`, which is still a stub.

## (ok) the GNM-shaped stream: no checkout has a command-stream draw harness to copy

### `SET_RESOURCES DRAW_INDEX_AUTO PM4 descriptor`

NOT COVERED by all 20 checkouts: ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT,
Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu,
peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4.

**What the sweep decided.** Nothing was copied. The SET_RESOURCES and DRAW_INDEX_AUTO handling is
written in `gpu/command_processor.cpp` against the packet decoder this port already had; the
resource record and SH_USER_DATA_* vertex-window fields are explicitly recorded as port
placeholders until the real GNM descriptor layout is decoded from the guest's own packets.

## (ol) the guest-facing submit socket: the layouts come from shadPS4, the socket is this port's

### `GCN T# V# buffer image resource descriptor PM4 SET_SH_REG DRAW_INDEX_AUTO submit`
### `GNM submit command buffer DCB GPU address heap resolve`

Both sweeps: NOT COVERED by all 20 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL,
PopCapFramework, RyGT, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm,
opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4).

**Ported, with `file:line`.** `gpu/command_processor.cpp` decodes the V# and T# from the vendored
reference: `third_party/refs/shadPS4/src/video_core/amdgpu/resource.h:16-35` (`struct Buffer`, 16
bytes) and `:154-178` (`struct Image`), plus
`third_party/refs/shadPS4/src/video_core/amdgpu/pm4_cmds.h:320-323` (`PM4CmdDrawIndexAuto`,
index count + VGT_DRAW_INITIATOR) and the PM4 type-3 header in
`third_party/refs/shadPS4/src/video_core/amdgpu/pm4_cmds.h:34-78`. GPL-2.0-or-later; attribution
is kept in `gpu/VENDOR.txt` and the vendored files retain their headers. This port's own
`xf_image_decode()` (`src/runtime/modules/libgnmdriver.c:3628`) and `p2_vsharp_decode()` (`:2898`)
read the same fields on the software path, and the two now agree on every draw.

**Not taken from a reference.** The submission socket itself (guest DCB address/size arrays ->
backend -> readback), `p2_gpu_submit_resolved()` and the `P2_GPU_BACKEND` opt-in are written here;
no checkout in the sweep implements this chain.

## (om) GCN-to-SPIR-V: the decode layouts come from shadPS4's shader_recompiler

### `GCN shader recompiler decode SPIR-V shadPS4`

NOT COVERED by all 21 checkouts listed by `tools/ref_search.py`; the code was ported from the
vendored shadPS4 source tree instead: `third_party/refs/shadPS4/src/shader_recompiler/frontend/
opcodes.h:2384-2428` (encoding masks), `frontend/decode.cpp:19-47,61-104,521-694` (detection,
lengths, SOP1/VOP1/VOP2/VOP3/SMRD/VINTRP/MIMG/EXP field layouts),
`frontend/opcodes.h:12-260,749-820,1067-1075,1294-1354,1391-1396` (opcode numbers),
`frontend/opcodes.h:2562-2591` and `frontend/translate/translate.cpp:356-441` (operands and
inline constants), `frontend/translate/vector_interpolation.cpp:66-122` (VINTRP),
`frontend/translate/export.cpp:174-232,240-251` (EXP targets),
`frontend/translate/vector_memory.cpp:700-715` (IMAGE_SAMPLE), and
`backend/spirv/emit_spirv.cpp` (module section ordering). GPL-2.0-or-later; attribution is in
`gpu/VENDOR.txt` and the source header of `gpu/shader_translator.cpp`. The SPIR-V 1.0 writer,
the `drawTranslated()` pipeline path, the V# fetch-descriptor layout mapping and the test blobs
are local code.

## (on) real guest PM4/SH state, VS fetch body and compressed PS export: layouts from shadPS4

### `MUBUF BUFFER_LOAD_FORMAT S_SWAPPC S_BUFFER_LOAD_DWORDX4 V_CVT_PKRTZ_F16_F32 compressed EXP`

`python3 tools/ref_search.py 'MUBUF BUFFER_LOAD_FORMAT S_SWAPPC S_BUFFER_LOAD_DWORDX4 V_CVT_PKRTZ_F16_F32 compressed EXP'`:
NOT COVERED by all 21 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework,
RyGT, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack,
orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4).

**Ported, with `file:line`.** The new decode and lowering use the vendored shadPS4 tree:
- `third_party/refs/shadPS4/src/video_core/amdgpu/resource.h:16-35` (`struct Buffer`):
  `num_format` is bits[14:12] and `data_format` bits[18:15] (the port's decoder had read
  num_format from bits[19:21], which refused the guest's real `32_32_32 float` attribute V#s);
- `frontend/opcodes.h:86-114` (SOP1 `S_MOV_B32=3`, `S_MOV_B64=4`, `S_WQM_B64=10`,
  `S_SETPC_B64=32`, `S_SWAPPC_B64=33`), `:1227-1236` (MUBUF `BUFFER_LOAD_FORMAT_XY=1`,
  `BUFFER_LOAD_FORMAT_XYZW=3`), `:199-205` (SMRD `S_LOAD_DWORDX4=2`,
  `S_BUFFER_LOAD_DWORDX4=10`);
- `frontend/decode.cpp:650-705` (SMRD sbase/offset fields) and `:896-914` (MUBUF two-dword
  layout: op bits[24:18], vaddr[39:32], vdata[47:40], srsrc[52:48], soffset[63:56]);
- `frontend/instruction.h:239-246` (EXP `en`, `target`, `compr` bit 10, `done`, `vm`);
- `frontend/translate/export.cpp:197-224` (compressed EXP unpacks two f16 pairs from src0/src1)
  and `frontend/translate/vector_alu.cpp:852-857` (`V_CVT_PKRTZ_F16_F32` packs two f32 into one
  VGPR); `frontend/translate/scalar_memory.cpp:51-92` (SMRD buffer/global load semantics).

**Local code.** The PM4 walker parity rules are transcribed from this repository's runtime
(`src/runtime/modules/libgnmdriver.c:15478-15573`, `gnm_it_name` at `:172-230`): zero-gap
resync, unknown type-3 opcode and non-zero-count NOP stepped one dword, type-2 payload count.
The guest VS trampoline/body split, attribute-table pointer (SH 0x4e/0x4f), constant V# (SH 0x54)
resolution, real-profile GCN test blob and SPIR-V dump are local code in
`gpu/command_processor.cpp`, `gpu/shader_translator.cpp` and `tests/test_gnm_hle.c`.

## (oq) the guest T#/S# bind real tiled surfaces, including Thin1DThin BC3

### `AMDGCN tiling Thin1DThin BC3 Display2DThin ComputeSurfaceAddrFromCoordMacroTiled`

`python3 tools/ref_search.py 'AMDGCN tiling Thin1DThin BC3 Display2DThin ComputeSurfaceAddrFromCoordMacroTiled'`:
NOT COVERED as a ready-made detiler by the 21 checkouts. The layouts are transcribed from
the vendored shadPS4 tree instead:
- `third_party/refs/shadPS4/src/video_core/amdgpu/resource.h:155-196` (`struct Image`:
  base_address, data_format, num_format, width, height, dst_sel, tiling_index, type,
  depth, pitch) is the T# field layout in `gpu/guest_texture.cpp`;
- `amdgpu/tiling.h:35-106` (`MicroTileMode`, `MacroTileMode`, `ArrayMode`),
  `:112-135` (`IsMacroTiled`), and `:94,116` (`Thin1DThin` = `Array1DTiledThin1`,
  micro-tiled only);
- `amdgpu/tiling.cpp:353-390` selects `P8_32x32_16x16` and `MacroTileMode::Mode_1x1_16`
  for Display2DThin at 32 bpp, one sample;
- `host_shaders/tiling.comp:66-119` (display micro order),
  `:167-174` (Thin micro order), and `:340-416` (macro-tiled address formula, 256-byte
  macro-sector step, pipe/bank bits) are ported in `gpu/guest_texture.cpp`.

**Local code.** `gpu/command_processor.cpp` reads the T# at SH 0x10+srsrc*4 and the S# at
SH 0x18+ssamp*4 from the pixel program's MIMG fields (`gpu/shader_translator.cpp:407-408,929-934`),
detiles linear 8/31 RGBA8, Display2DThin 10 RGBA8 and Thin1DThin 13 BC3, and uploads BC3 as
`VK_FORMAT_BC3_UNORM_BLOCK` (`gpu/renderer.cpp:1304-1358`). The runtime's independently written
BC3 atlas walk (`src/runtime/modules/libgnmdriver.c`) agrees with the micro-tile order and its
atlas probe reports non-zero samples in both the 4096x4096 and 2048x2048 sources. The real DCB
dumps (`/tmp/dcb_oo2/00674-dcb[0].bin` dword 621) show the guest's malformed `DRAW_INDEX_AUTO`
payload `0xC0017900` is the following `SET_UCONFIG_REG` header; it is refused by name.

## (or) PM4 packet framing: the DRAW word at DCB 621 is inline data, not a draw

### `PM4 type0 header base count DrawIndexAuto packet framing`

`python3 tools/ref_search.py 'PM4 type0 header base count DrawIndexAuto packet framing'`:
shadPS4 `src/video_core/amdgpu/pm4_cmds.h:28-36` (`PM4Type0Header`: base bits[15:0],
count bits[29:16], N = count+1) and `:44-57` (`PM4Type3Header`: opcode bits[15:8], count
bits[29:16], N = count+1), `:292-324` (`PM4CmdDrawIndexAuto`: index_count then
draw_initiator); `src/video_core/amdgpu/liverpool.cpp:287-292` treats type 0 as an
unimplemented packet; RyGT `renderer/src/video_core/amdgpu/pm4_type0.h:12-29` validates
type-0 base/count against the register array; bbport `tests/test_cp_decoder.cpp:149-165`
classifies a type-0 packet with a three-word body as a bad packet; orbital-qemu
`hw/ps4/liverpool/lvp_gfx.c:456-539` decodes type-0 base/count. Misses: GPCS4, Kyty,
OrbisGL, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, resogun-recomp,
uplift, vulkan-ps4, ChonkyStation4, PopCapFramework, pebble2mac/nx and peggle2recomp do not
cover the exact type-0 framing used here.

**What the captured stream says.** `/tmp/dcb_oo2/00674-dcb[0].bin` dwords 621-634:
`0xC0012D00` looks like `DRAW_INDEX_AUTO` (type 3, count 1), but its payload is
`0xC0017900 0x242` and the next word is `0x4`. `0xC0017900` is a `SET_UCONFIG_REG` header,
`0x242` is `VGT_PRIMITIVE_TYPE`, and `0x4` is its value. The real packet therefore starts at
622. The old walker consumed 622-623 as the draw payload, then accepted `0x4` as a type-0
packet and swallowed the `SET_CONTEXT_REG` at 625 (`0x102 = 0xA`). The local `Pm4Walker`
skips a DRAW header only when its first payload is a known type-3 header, its second payload
is a small register index, and the inner packet fits in the stream. A genuine type-0 write
with a data payload still decodes. The test `tests/test_pm4_walk.cpp` replays the captured
words and asserts the packet offsets and the preserved `SET_CONTEXT_REG`.

## (os) vertex user constants: one module per program, values in a per-draw UBO

### `shader user data constant buffer S_BUFFER_LOAD_DWORDX4 module cache`

`python3 tools/ref_search.py 'shader user data constant buffer S_BUFFER_LOAD_DWORDX4 module cache'`:
shadPS4 `frontend/translate/translate.cpp:91-95` initializes the user-data SGPRs; 
`frontend/translate/scalar_memory.cpp:63-85` lowers `S_BUFFER_LOAD_*` through `ReadConstBuffer`;
`backend/spirv/spirv_emit_context.cpp:178-184` loads from the flat buffer, `:787-806` builds a
push-constant block with explicit member offsets, and `:1298-1322` implements `read_const`
against that flat buffer; `video_core/renderer_vulkan/vk_rasterizer.cpp:803-807` copies the
stage's `flattened_ud_buf` into the stream buffer per draw. KytyPlus and BBPort do not carry a
GCN VS user-constant UBO path. The port's difference: the transform's fixed 16-dword window is
a `Uniform` block with `Offset = dword*4` rather than a flat `StorageBuffer`.

**Local evidence.** `gpu/shader_translator.cpp:518-544` builds the block and `:1066-1078`
lowers the four loads; the cache key at `:1136-1175` omits the values. `gpu/renderer.cpp:23-83`
adds the descriptor and 64-byte buffer, `:1057` writes the draw's block. The real run compiled
3 modules (one VS, two PS) with 23,991 cache hits; `tests/test_shader_cache.cpp` asserts the
same SPIR-V for 1.5 and 0.5 and refuses dword 16 by name, and `tests/test_gnm_hle.c:676-712`
asserts the cached modules draw 36,000 then 4,000 pixels.

## (ot) pixel user data: one module per program, values in a second per-draw UBO

### `pixel user data SGPR constant buffer per draw uniform buffer`

`python3 tools/ref_search.py 'pixel user data SGPR constant buffer per draw uniform buffer'`:
shadPS4 `frontend/translate/translate.cpp:91-95` initializes the user-data SGPRs;
`frontend/translate/scalar_memory.cpp:63-85` reads them through `ReadConstBuffer`;
`backend/spirv/spirv_emit_context.cpp:1298-1322` implements `read_const` against the flat
buffer; `video_core/renderer_vulkan/vk_rasterizer.cpp:803-807` copies each stage's
`flattened_ud_buf` into the stream buffer per draw. KytyPlus and BBPort do not carry a GCN PS
user-data path. The port's difference: the pixel stage's fixed 16-dword window is a `Uniform`
block at set 0 binding 2 with `Offset = dword*4`, separate from the VS block at binding 0.

**Local evidence.** `gpu/shader_translator.cpp:684-700` lazily lowers PS s0..s15 through
`Module::userConstant`; `:1154-1163` refuses a missing block by stage, SGPR, SH register and
dword, and `:1220-1236` does the same on a cache hit. The cache key at `:1175-1198` has stage,
vertex components, fetch body and program words through `s_endpgm`; it has no constant values.
The VS sbase check at `:1069-1087` refuses every non-4 window by name; no
driver-constant/`VGT_SHADER_STAGES` input exists in `gpu/`. `gpu/command_processor.cpp:650-651`
and `:873-876` fill the pixel block from SH 0x0c..0x1b. `gpu/renderer.cpp:23-51` adds binding
2, `:78-88` creates the 64-byte buffer, `:1068` updates it, `:1282-1318` writes both bindings.
The real run stayed at 3 modules (one VS, two genuinely different PS) with 24,311 cache hits;
`tests/test_shader_cache.cpp` asserts PS `ps_constant_dword_mask == 1`, binding 2, offsets
0..60, identical SPIR-V for 1.0/0.5 and the named missing-block refusal;
`tests/test_gnm_hle.c` renders red 255 then 64 through one module.

## (ou) translated primitive topology and the present-source evidence

### `VGT_PRIMITIVE_TYPE TriangleStrip QuadList primitive type enum`

`python3 tools/ref_search.py 'VGT_PRIMITIVE_TYPE TriangleStrip QuadList primitive type enum'` and
`'GT_PRIMITIVE_TYPE'`: no checkout carries the PS4 name-to-value table as a whole. ChonkyStation4
`ChonkyStation4/GCN/RegisterOffsets.hpp:7082`, RyGT/Ryty
`core/libs/prx/libSceAgc/Shader/include/ShaderConstants.hpp:19` and bbport
`tools/re/pm4_scan_names.py:71` name the register; GPCS4 `Tools/gc_9_2_1_sh_mask.h:21091` and
orbital-qemu `hw/ps4/liverpool/gca/gfx_7_2_sh_mask.h:15457` give its `PRIM_TYPE` field; no file
maps the values to Vulkan topologies. Nothing was copied; the 4/list and 6/strip mapping is this
port's own and `gpu/VENDOR.txt` (ou) records it.

**Local evidence.** The translated pipeline was always `TRIANGLE_LIST`
(`gpu/renderer.cpp:1022-1034` now maps it). `TranslatedDraw` carries the guest value
(`gpu/renderer.hpp:231-235`) from `state_.pipeline.primitive_type`
(`gpu/command_processor.cpp:887`). The present path is `p2_vo_present_flip`
(`src/runtime/modules/libvideoout.c:4168`) with the software page as source; the translated target
is read only by the diagnostic `P2_GPU_PRESENT_CAPTURE` (`libvideoout.c:440-460`,
`libgnmdriver.c:16403`). At flip 200 that target is one white colour, so it is not the title and
was not substituted. `tests/test_gnm_hle.c:729-789` asserts a four-index strip at 36,000 and a
full-target strip at 64,000 pixels; before the fix they were 18,000 and 32,000.

## (ov) named colour targets, sampling, blend and the guest viewport

### `render target cache CB_COLOR0_BASE framebuffer key`

`python3 tools/ref_search.py 'render target cache CB_COLOR0_BASE framebuffer key'`: NOT COVERED
by all 21 checked-out references (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework,
RyGT, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack,
orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4). No checkout carries a
persistent colour-target cache keyed by a guest target address or a path that samples a rendered
target by matching the T# base to a target.

### `blend state SrcAlpha OneMinusSrcAlpha pipeline`

`python3 tools/ref_search.py 'blend state SrcAlpha OneMinusSrcAlpha pipeline'`: NOT COVERED by
the same 21 checkouts. No checkout maps CB_BLEND0_CONTROL's enable/state to a SrcAlpha /
OneMinusSrcAlpha Vulkan pipeline. (ou) already recorded that VGT_PRIMITIVE_TYPE's 4/6 topology
mapping is local.

**Local evidence.** `CB_COLOR0_BASE` is decoded as a 256-byte-unit target address
(`gpu/command_processor.cpp:891-893`) and creates a persistent `RenderTarget` keyed by that
address (`gpu/renderer.cpp:1153-1211`); first use clears to transparent black, later draws use a
LOAD render pass, barriers move layouts, and a T# whose base matches a rendered target binds its
image instead of detiling guest memory (`gpu/command_processor.cpp:1141-1155`,
`gpu/renderer.cpp:1690-1725`). `CB_BLEND0_CONTROL` bit 30 enables blend
(`gpu/command_processor.cpp:1364-1368`), applied as SrcAlpha/OneMinusSrcAlpha colour with
One/OneMinusSrcAlpha alpha and ADD (`gpu/renderer.cpp:1028-1037`). The four guest viewport
registers 0x10F..0x112 are applied when sane (`gpu/command_processor.cpp:896-921`,
`gpu/renderer.cpp:1288-1315`). `VGT_PRIMITIVE_TYPE` at uconfig 0x242 is now read by
`writeUConfigReg` (`gpu/command_processor.cpp:1384-1391`). `tests/test_gnm_hle.c:900-1141`
covers the chain, including a headless destination sampling a rendered target; the real run at
flip 450 logged
`[gpu] readback reads named target 0x1fc768000: 22676 named-target draw(s), 554 sampling a rendered target, 21703 blended`
and its capture is the title with correct hue after the probe's BGRA->RGB fix
(`src/runtime/modules/libvideoout.c:456-465`). No upstream code was copied; `gpu/VENDOR.txt`
(ov) records the delta.

## (ow) presenter reads the translated Vulkan flip target

### `present flip target Vulkan target readback presenter`

`python3 tools/ref_search.py 'present flip target Vulkan target readback presenter'`: NOT COVERED
by all 21 checked-out references (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework,
RyGT, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack,
orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4). No checkout copies a
Vulkan render target into a registered scanout buffer at a flip or reads a named Vulkan target
back for presentation.

### `sceVideoOutSubmitFlip present named render target`

`python3 tools/ref_search.py 'sceVideoOutSubmitFlip present named render target'`: NOT COVERED by
the same 21 checkouts. No checkout ties `sceVideoOutSubmitFlip` to a named Vulkan/GNM colour
target.

**Local evidence.** `gpu/renderer.cpp:1724-1741` looks up any named target by key;
`gpu/p2gpu.cpp:319-365` reads it back to B8G8R8A8 (`p2_gpu_target_extent` /
`p2_gpu_read_target`, C API `:1045-1060`). `src/runtime/modules/libgnmdriver.c:16355-16378` sets
the headless canvas to the registered scanout surface (`p2_vo_surface()`, 1920x1080) unless
`P2_GPU_BACKEND_WIDTH/HEIGHT` are set, and wraps the readback (`:16428-16443`);
`p2_gnm_present_alias_clear` (`:4997-5001`) drops the composition alias when the presenter writes
the buffer. `src/runtime/modules/libvideoout.c:443-517` derives the target key from the
presented buffer address, checks the target extent against the registered surface (1:1,
fail-closed on mismatch or missing target), copies the target with the R/B swap into the flip
buffer and logs once; `:4368` calls it in `p2_vo_present_flip`, and `:585` lets the dump gate pass
a translated present. Real final-binary run (`/tmp/ow_final.log`, exit 0):
`[hle] flip #1: presented the translated target 0x1fb160000 (1920x1080) instead of the software page`,
548 flips, 8 frames; `tools/frame_compare.py` against the reference: 7 of 8 title frames, median
1,340 colours, 100.0 % lit, colour_ratio 0.984. No upstream code was copied; `gpu/VENDOR.txt`
(ow) records the delta.

## (ox) persistent readback staging, two-slot translated draws and bounded texture images

### `host visible staging buffer readback persistent fence`

`python3 tools/ref_search.py 'host visible staging buffer readback persistent fence'`: NOT COVERED
by all 21 checked-out references (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework,
RyGT, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack,
orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4). No checkout keeps a
persistent host-visible (HOST_CACHED) staging buffer, command buffer and fence for reading a
rendered target back to the host.

### `presenter copy framebuffer flip bgra swap alias`

`python3 tools/ref_search.py 'presenter copy framebuffer flip bgra swap alias'`: NOT COVERED by
the same 21 checkouts. No checkout has a shared presenter copy helper with BGRA -> R,G,B,A row
swapping, pitch handling, extent-mismatch refusal and alias clear.

### `texture image destroy cache guest texture bind release`

`python3 tools/ref_search.py 'texture image destroy cache guest texture bind release'`: NOT
COVERED by the same 21 checkouts. No checkout destroys the replaced guest texture image when a
texture format is bound again or removes destroyed images from its tracking list.

**Local evidence.** `gpu/p2gpu.cpp:428-540` keeps one persistent host-visible readback staging
buffer, command buffer and fence and prefers `VK_MEMORY_PROPERTY_HOST_CACHED_BIT`;
`readImageLocked` (`:541-617`) records alloc/record/submit+wait/host copy and returns the
counters through `p2_gpu_profile_take` (`:1199-1212`). `src/runtime/modules/libvideoout.c:468-570`
shares `swap_bgra_row`, `read_translated_target`, `p2_vo_present_translated_pixels` and
`p2_vo_present_translated_target` between the presenter (`:588`) and capture (`:633-654`);
`tests/test_presenter_copy.c` is the ctest `presenter_copy` case (`tests/CMakeLists.txt:229-232`).
`gpu/renderer.cpp:1245-1300` and `:1629-1693` run the translated draw path on two slots with
per-slot resources and a same-target colour barrier; `fence_in_use_` tracks submitted slots, the
fence is reset only immediately before submit, headless/swapchain draws wait all slots, and
`bindTextureFormat` (`:1792-1838`) destroys the previous `bound_image_` after
`waitAllDrawSlots()`; `destroyImage`/`destroyBuffer` (`:416`, `:612-638`) wait all slots
before destroying the view/sampler/image in that order and remove the image from `images_` and
adjust `memory_allocated_bytes`. The diagnostic
`[gpu-mem]` run measured 256 tracked images / 5,247,451,830 bytes, all 2048x2048 `fmt 137`
(BC3), before the fix; final runs (`/tmp/ox_memfix.log`, `/tmp/ox_scan.log`,
`/tmp/ox_finalrate.log`, `/tmp/ox_default.log`) reached 682 flips with no
`Not enough memory for command submission`. No upstream code was copied; `gpu/VENDOR.txt`
(ox) records the delta.

## (oy) per-flip maps cache, bounded texture caches and gated shader prints

### `CB_COLOR0_BASE`

`python3 tools/ref_search.py 'CB_COLOR0_BASE'`: only register-name constants —
`orbital-qemu/hw/ps4/liverpool/gca/gfx_7_2_d.h:40` (`#define mmCB_COLOR0_BASE 0xa318`) and
`shadPS4/src/core/devtools/gcn/gcn_context_regs.cpp:48-49`. NOT COVERED by 18 checkouts
(EmuFive, OrbisGL, PopCapFramework, Ryty, liborbis, obliteration, oosdk_libraries,
opengnm-stack, peggle2recomp, resogun-recomp, uplift, vulkan-ps4 and others). No checkout
implements the local target-keyed render-target cache.

### `texture cache hash`

`python3 tools/ref_search.py 'texture cache hash'`: NOT COVERED by all 21 checkouts
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT, Ryty, bbport, fpPS4,
liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
resogun-recomp, shadPS4, uplift, vulkan-ps4). No checkout caches decoded textures or Vulkan
images by a content hash re-validated once per decode epoch.

### `/proc/self/maps`

`python3 tools/ref_search.py '/proc/self/maps'`: hits `bbport/src/probe.c:290` (a probe) and
`shadPS4/externals/mesa-kosmickrisp/externals/mesa/src/util/xmlconfig.c:828` (Mesa). NOT
COVERED by 15 checkouts (ChonkyStation4, EmuFive, GPCS4, OrbisGL, PopCapFramework, fpPS4,
liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
resogun-recomp, uplift, vulkan-ps4). No checkout caches the readable-span table for a
per-flip mapping guard.

### `gnm_submit_buffer`

`python3 tools/ref_search.py 'gnm_submit_buffer'`: NOT COVERED by all 21 checkouts. No
checkout provides a per-buffer timeline cost split (resolve / software decode / GPU backend)
for the HLE submission path.

**Local evidence.** `gpu/command_processor.cpp:178-206`, `:354`, `:1263-1304` add
`guest_texture_hash`/`guest_texture_key`, a per-epoch validation with `decode_epoch_`, and an
8-entry `bc3_cache_` (`gpu/command_processor.hpp:362-371`); `gpu/renderer.cpp:1846-1906` and
`gpu/renderer.hpp:225`, `:375-379` add the 8-entry LRU `cached_textures_` behind
`bindCachedTexture` with `destroyImage` on eviction and clear on shutdown;
`src/runtime/modules/p2rtti.c:137-207` caches the readable-span table under an atomic lock with
a 20 ms rebuild floor; `gpu/command_processor.cpp:141-176` and
`src/runtime/modules/libgnmdriver.c:15345-15386`, `:18528-18553`, `:4780-4795` add the
`P2_GPU_DRAW_COST` and `[gnm-cost]`/`[cost]` timing splits. Measured: BC3 uploads 923 -> 2,
title-phase median 115.0 -> 16.7 ms (59.92 flips/s). No upstream code was copied; `gpu/VENDOR.txt`
(oy) records the delta.

## (oz) title screen blocker: pad-to-menu event translation missing

### `NewButtonDevice OnEvent screen+0x48 menu state machine`

`python3 tools/ref_search.py 'NewButtonDevice' 'OnEvent' 'screen+0x48' 'menu state machine'`: NOT COVERED by all 21 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4). The screen switch, `NewButtonDevice`, and `MainMenuStateController` classes are game-specific; no upstream implements PopCap's `Sexy::OrbisAppDriver` front-end message plumbing. The pad path delivers type-0xe id=6 to `NewButtonDevice::OnEvent` (`0x402e2f20`), but the menu controller only accepts message ids 1/5. The translation layer is guest-internal and never runs.

**Local evidence.** oz7: `P2_CODE_COUNT=302470` at `0x40302470` (dispatch) shows listener `[GameApp+0x100]+0x178` = `NewButtonDevice` vt `0x40c2d840`, `vt[0x28]=0x402e2f20`. oz5: Cross press drives switch state `0x220` 1→2, `ctl+0x1c=1`, profile valid, but `screen+0x48` stays 0; pump waits for `{2,7}`. oz9: `P2_CODE_COUNT=2f7130` (screen switch update) hits 8×. oz12: `P2_CODE_COUNT=2e2f20` (NewButtonDevice::OnEvent) hits 0× — the listener chain does not forward a translated event to the menu. Watch on `[screen+0x90]+0x48` (screen vt `0x40c2f8f0`) reports no store. Secondary vt `0x40c2f8f0` vs primary `0x40c2faa0` base-offset mismatch suspected.


## (pa) ring ready bytes are button click flags; state-2 wait table corrected

### `screen switch state table result code 0x48`

`python3 tools/ref_search.py 'screen switch state table result code 0x48'`: NOT COVERED by all 21 checkouts
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp,
shadPS4, uplift, vulkan-ps4). The switch state table `0x403000a0` / jump table `0x40300220` is this image's
own front-end code. Measured (pa): state 2 entry `0x40300108` maps screen+0x48 7 -> switch state 1, 2 -> 3,
3 -> 4, 1 -> 5, 6 -> 6; only 0, 4, 5, 8 and unreadable values fall through. `work/logs/pb5.log:4721` shows
the switch in state 5 with screen+0x48 = 1. `src/runtime/modules/p2gate.c:117` now returns no wait for 1,
2, 3, 6, 7 and wait otherwise; `src/runtime/modules/libgnmdriver.c:17387` prints `{1,2,3,6,7}`;
`tests/test_pump_gate.c:116` checks each case.

### `NewButtonDevice click completion flag ring ready byte`

`python3 tools/ref_search.py 'NewButtonDevice click completion flag ring ready byte'`: NOT COVERED by all 21
checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT, Ryty, bbport, fpPS4,
liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
resogun-recomp, shadPS4, uplift, vulkan-ps4). The ring nodes and job flags are PopCap/Sexy engine code
inside the image. Local evidence: `src/runtime/modules/p2gate.c`; ring node `+0x30` holds the 1-byte flag
allocated at `0x402f6c14` in `0x402f6bd0`, set by `0x403630d0` from the `NewButtonDevice` completion list
fired by `0x402e3180` (`0x402e2fb0`); `work/logs/pb4.log` shows the press flag `0x55ff25a624b0` is not one of
the six ring flags; `work/logs/pa1.log` shows six jobs created (keys 0..4, -1) during the first press;
`work/logs/pa2.log:2606..2616` shows the second press writing screen+0x48 4, 5, 0, 1 and starting
`GetNetworkPrivlegesThread`; `work/logs/pb16.log:2604` hits `0x403b154a`.


## (pb) first-press completion is synchronous guest code; new adapters built after keydown; pad connected flag fixed

### `scePadGetControllerInformation connectedCount connected` / `pad reader keyboard connected flag race` / `NewButtonDevice key event screen switch same press`

`python3 tools/ref_search.py 'scePadGetControllerInformation connectedCount connected'
'pad reader keyboard connected flag race' 'NewButtonDevice key event screen switch same press'`:
NOT COVERED by all 21 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework,
RyGT, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack,
orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4). The second wording
`scePadGetControllerInformation` / `scePadReadState` hits shadPS4 `src/core/libraries/pad/pad.h:287`,
`src/core/libraries/pad/pad.cpp:135`, `pad.cpp:468` (connectedCount/connected from input state),
plus ChonkyStation4, GPCS4, RyGT, Ryty and bbport. No upstream code was copied.

### B73 — pad reports disconnected when only a gamepad or scripted input supplies buttons

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| B73: pad connection flag races / ignores scripted input | the evdev keyboard reader and the SDL3 gamepad reader wrote one `g_pad.connected` flag directly, and `P2_PAD_SCRIPT` never set it (`src/runtime/modules/libpad.c:470`, `:605`, `:389`) | none (input path) | **fixed (pb)**: `pad_connected_locked()` at `libpad.c:238` ORs keyboard, gamepad and scripted sources; builder `:389` and controller info `:812` use it | `tests/test_pad.c:40`, `:51`, `:172` pass; `ctest` 40/40 before commit; guest run `work/logs/pb2.log` exit 0 (keyboard present, so unchanged there) |

**Local evidence.** `work/logs/pc4.log` stack at `0x402e3180`: `0x402e3180 <- 0x402e2fb0 <-
0x402e4770 <- 0x40351485 <- 0x40806ada <- 0x4033e915 <- 0x403024f0 <- 0x405effc5 <- 0x405f1473
<- 0x404b361d`; no HLE wait/queue/worker between keydown and flag store. `0x402f6990` stack:
`0x4033e6c0 <- 0x408072e8 <- 0x4033e915 <- 0x402fb3ce <- 0x40300fb7` after keydown returns.
`work/logs/pc3.log` press order; `work/logs/pb2.log` single-press run state 2, `screen+0x48=0`,
post-press frames in `/tmp/pb2post`.


## (pc) full menu frame, CB_BLEND0_CONTROL factors/ops, and the post-menu white transition

### `CB_BLEND0_CONTROL separate_alpha_blend SrcAlpha additive blend` / `DRAW_INDEX_AUTO index_count misaligned PM4 packet`

`python3 tools/ref_search.py 'CB_BLEND0_CONTROL separate_alpha_blend SrcAlpha additive blend'
'DRAW_INDEX_AUTO index_count misaligned PM4 packet'`: NOT COVERED by all 21 checkouts
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT, Ryty, bbport, fpPS4,
liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
resogun-recomp, shadPS4, uplift, vulkan-ps4). The blend-control layout is in shadPS4
`src/video_core/amdgpu/regs_color.h:44-58`; its Vulkan mapping is in
`src/video_core/renderer_vulkan/vk_graphics_pipeline.cpp:304-316` and `liverpool_to_vk.cpp:189-260`
(separate_alpha_blend clear reuses the color factors and op). No upstream file was copied.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| B74: additive menu glows drawn source-over | `gpu/renderer.cpp:1079-1089` hardcoded SrcAlpha/OneMinusSrcAlpha/Add for every blended draw (bit 30) and ignored the guest's destination factor, op and alpha fields; `0x40000504` is source-over but `0x40000104` is additive SrcAlpha/One/Add. Fixed (pc): `gpu/blend_state.hpp:43-63` decodes the shadPS4 GCN layout, `gpu/renderer.cpp:15-53,1116-1129` maps factors/ops to Vulkan, and the pipeline key carries the whole word (`gpu/renderer.hpp:86-89`, `gpu/command_processor.cpp:41,57,980`). | shadPS4 `regs_color.h:44-58`, `vk_graphics_pipeline.cpp:304-316` | fixed (pc), `implemented`, `unit-tested`, `integration-tested`, `guest-verified` | `tests/test_blend_state.cpp:23-60` checks 0x40000504, 0x40000104, enable bit 30 and separate alpha; `tests/test_gnm_hle.c:1065-1073` pins the hardware alpha A191 (alpha reuses SrcAlpha/OneMinusSrcAlpha); fresh run `work/logs/pc29.log` / frame `/tmp/pc29post/frame-0003.png` shows the menu's additive glows. |
| B63: every text run loses its first letter | guest text layout emits no quad for the first capital of each uppercase run; no port fetch, gate, packet decoder or bind drops it (the (lk)/(li) census remains conclusive) | the guest's own glyph/run-split emit | open (pc): confirmed on the settled menu (`INGLE LAYER`, `ULTIPLAYER`, `TORE`, `ACK`, `ELECT`, `EW!`) | `work/logs/pc29.log`, `/tmp/pc29post/frame-0003.png`; `/tmp/bk5.png`, `/tmp/sl5.png`; earlier `work/logs/lk3.log`, `li9.log` |
| B75: after a menu Cross activation the transition stays white | with the selected item moved by D-pad Up, the second Cross enters `state(0x220)=3 ... +0x48=2` with `b0 vt=0x40c36800 "21SingleplayerModeState" b0+0x118=0x9` and target `name98 vt=0x40c36920 "20StoreStateController"`; every posted frame afterwards is white (1 distinct colour) while the Singleplayer loader stays at 0x9 | `SingleplayerModeState` load at `+0x118`; store controller activation | open (pc) | `work/logs/pc26.log:3009,3041`; `work/logs/pc27.log:2925`; the plain second Cross at the settled menu (`work/logs/pc30.log:3028`) only sets `StoreStateController+0x19=1` and leaves the switch at state 2. |

**Menu draw timing.** The menu's full draw set is present once its entry animation settles: fresh
`P2_PAD_SCRIPT="18000:4000,24000:0"` run `work/logs/pc29.log` exits 0 and frames at flips 1180-1183
(`/tmp/pc29post/frame-0000..0003.png`) show the five items (SINGLE PLAYER, MULTIPLAYER, STORE, trophy,
gear), profile `rylie`, two top-right badges, and the BACK and SELECT pills. The earlier `P2_FRAME_AFTER=1020`
capture was the title/menu transition; 
`work/logs/pc24.log` at flip 1180 still shows the menu mid-animation (no bottom pills), and
`/tmp/pc29post` at flip 1183 shows the settled frame. No port draw is missing from the menu.

## (pd) — plain Cross on STORE: NpWebApi, MsgDialog and NpCommerce

**Reference files.** `shadPS4/src/core/libraries/np/np_web_api/np_web_api.cpp:539,969`
(`sceNpWebApiSendRequest` export), `np_web_api/np_web_api_internal.cpp:776` (signed-in check
`NOT_SIGNED_IN`), `:1852` (header lookup returns OK with empty value on a missing header),
`shadPS4/src/core/libraries/np/np_error.h:446-476` (error codes `0x80552901..0x8055291F`),
`shadPS4/src/core/libraries/system/msgdialog_ui.cpp:177` (`TRC_EMPTY_STORE` text "No product
available in the store."), `shadPS4/src/core/libraries/system/msgdialog.cpp` (mode 3 system
dialog), `shadPS4/src/core/libraries/np/np_commerce/np_commerce.cpp:21,66,87,176` (commerce
dialog lifecycle and exports).

**Reference sweep.** `python3 tools/ref_search.py 'sceNpWebApiSendRequest NOT_SIGNED_IN
np_web_api' 'sceMsgDialogOpen TRC_EMPTY_STORE No product available in the store'
'sceNpCommerceDialogInitialize Open UpdateStatus'`: NOT COVERED for all three phrases by all 21
checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT, Ryty, bbport,
fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu,
peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4). The behaviour is taken from the
shadPS4 files above; no upstream file was copied verbatim.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| B76: plain Cross on STORE self-closed with no drawn next screen | all 11 `libSceNpWebApi`, 5 `libSceMsgDialog` and 7 `libSceNpCommerce` imports were unimplemented (returned 0): CreateContext found no signed-in user, CreateRequest never wrote a request id, SendRequest faked success without a response, and MsgDialog had no polled system-dialog state or overlay | `libSceNpManager` signed-in state/online id, `OrbisHttpTransaction` at `0x405f284f`, `OrbisMarketplaceDriver`, `OrbisNetworkConnectivityDriver` | **closed for the offline presentation (pd)**: ported `libnpwebapi.c:161-427` (`NOT_SIGNED_IN 0x80552907`, request ids `((s64)ctx<<32)|n`), `libmsgdialog.c:141-500` (`TRC_EMPTY_STORE` "No product available in the store.", RUNNING/FINISHED, RGBA modal drawn by `libvideoout.c:4482`), `libnpcommerce.c:1-240`; online catalog still needs a real PSN session and is not faked | `tests/test_npwebapi.c` (npwebapi ctest) passes; fresh guest run `work/logs/pd_store.log` exit 0: Cross 33.025 s (`:2934`), CreateRequest/SendRequest `NOT_SIGNED_IN` (`:2946-2947`), `sceMsgDialogOpen mode 3` (`:2948`), front manager state 2 with `StoreStateController[+0x19]=1` (`:2951`) after MainMenu+0x48 4->5->0->1->0 gate writes (`:2936-2949`), overlay drawn (`:2960`), `/tmp/store_final/frame-0020.png` = 21,124 colours, 100.0 % non-black, 40.5 flips/s |
| B75: Singleplayer transition stays white / `+0x118=0x9` (and the path with a pending store response holding state 5) | after the menu Cross with D-pad Up the second press enters `state(0x220)=3 ... +0x48=2` and starts `21SingleplayerModeState` load (`+0x118=0x9`), then stays white; the plain STORE press now reaches its original offline dialog instead (B76 closed) | `21SingleplayerModeState` loader, dialogs/UI input, B63 | open; the STORE offline branch no longer self-closes (pd) | `work/logs/pc26.log:3009`, `work/logs/pc27.log`; `work/logs/pd_store.log:2951` for the STORE branch |
| B63: every text run loses its first letter | guest text layout emits no quad for the first capital of each uppercase run | the guest's own glyph/run-split emit | open; unchanged (pd) | `work/logs/pc29.log`, `/tmp/pc29post/frame-0003.png`; the system dialog overlay uses the port's own 5x7 font, while the guest store panel behind it still shows the guest's clipped runs |


## (pe) — system MsgDialog pad Cross/Circle accept and modal input consumption

### `sceMsgDialogUpdateStatus pad accept Cross Circle` / `MsgDialog GetResult Terminate buttonId OK modal input`

`python3 tools/ref_search.py 'sceMsgDialogUpdateStatus pad accept Cross Circle'
'MsgDialog GetResult Terminate buttonId OK modal input'`: NOT COVERED by all 21 checkouts
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT, Ryty, bbport, fpPS4,
liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
resogun-recomp, shadPS4, uplift, vulkan-ps4). The search is phrase-based; the dialog/input shape
was read from shadPS4 `src/core/libraries/system/msgdialog.cpp`,
`src/core/libraries/system/msgdialog_ui.cpp:177` and `src/core/libraries/pad/pad.cpp`.
No upstream code was copied.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| B76 (follow-up): system MsgDialog ignored pad OK/close and the guest menu re-ran STORE on the OK press | no pad path in `libSceMsgDialog` (only the 6 s timer on UpdateStatus), guest pad reads still delivered the press to the menu, and the first read-only scripted view ORed past steps so a release never cleared the press | pad plus dialog input path (`p2_input_time_mask`) | **fixed (pe)**: `libmsgdialog.c:212` accepts fresh Cross/Circle and is polled from UpdateStatus (`:246`) and `p2_msgdialog_draw_rgba` (`:483`); `g_pad_prev` recorded at Open (`:201`); `libpad.c:460` hides consumed buttons from the guest until release; `libpad.c:423,450` read-only view uses `p2input.c:69` latest-step time mask | `tests/test_npwebapi.c:203-231` and `tests/test_input_script.c:52-60` pass; fresh 60 s guest run `work/logs/pe_ok4.log` exit 0: dialog open `:2970`, opening press consumed `:2973`, fresh pad Cross accepted `:3004` (`accepted (pad Cross (OK))`), GetResult ok `:3007`, Terminate `:3008`, only requests `...2` (`:1661`) and `...3` (`:2968`), frames `out/frames/pe_ok/frame-0020,0025,0026,0060.png` show dialog then clean menu with STORE selected (flip 1426 onward), 1,603 flips presented, still running at 60 s |
| B75: Singleplayer transition stays white / `+0x118=0x9` | unchanged: after the menu Cross with D-pad Up the second press enters `state(0x220)=3 ... +0x48=2` and starts `21SingleplayerModeState` load (`+0x118=0x9`), then stays white | `21SingleplayerModeState` loader, B63 | open; unchanged (pe) | `work/logs/pc26.log:3009`, `work/logs/pc27.log` |
| B63: every text run loses its first letter | guest text layout emits no quad for the first capital of each uppercase run | the guest's own glyph/run-split emit | open; unchanged (pe) | `work/logs/pc29.log`, `/tmp/pc29post/frame-0003.png` |
| B75: Singleplayer stays white / `+0x118=0x9` | **closed as input-driven (pf)**: `+0x118=9` is SingleplayerModeState's normal active StoryMode state; the white frame is the 500 ms FadeScript and then SayScript waits for input. The old script stopped after the activation Cross; continuing Cross at 43/52/60/68 s completes AreaProgressionState -> StageProgressionState -> Level and reaches the world map and tutorial level | scripted pad input (now with optional stick axes) | **closed/reclassified (pf)** | `work/logs/pf_ok.log:3119-3128,3158`; `out/frames/pf_ok/flip-1800.png` (world map), `flip-2160.png` (tutorial AIM WITH THE LEFT STICK); earlier `work/logs/pc26.log:3009` was the fade window |
| B77: tutorial/aim rendering white/black bands and sparse overlay | **bands fixed (pg)**: target `0x1f7568000` is logically 1215x1080 (guest NOP extent hint after `CB_COLOR0_CMASK` at `0x31F..0x322`), but the renderer created every named target at 1920x1080 while the sampled `T#` is 1215x1080, squeezing the scene and leaving white/black bands. Remaining: alternating pure-white/sparse frames (cause not found) and an intermittent 52 s stall | GPU colour-target extent (`parseCbExtentHint`, `cb_extents`, renderer target size/renderArea/scissor); page/present or overlay for the remaining alternation | **partially fixed (pg)**: full tutorial board/pegs/HUD frames without bands at `b77_cap1` flips 1280/1360/1400; alternating white frames remain; B77 still open | `work/logs/pg_ok.log` (exit 0, 1463 flips, stick inputs at 72/76 s); `out/frames/pg_ok/flip-*.png`; earlier viewed `/tmp/b77cap/flip-1280,1360,1400.png` (full scene) vs `1300,1320,1340,1380,1420.png` (mostly white/sparse); unit test `test_pm4_walk` passes |
| B63: every text run loses its first letter | guest text layout emits no quad for the first capital of each uppercase run | the guest's own glyph/run-split emit | open; unchanged (pg) | `work/logs/pc29.log`, `/tmp/pc29post/frame-0003.png` |

## (pg) partial pass — logical colour-target extent from the CB NOP hint

**Reference files.** `shadPS4/src/video_core/amdgpu/liverpool.cpp:375-395` and
`src/video_core/amdgpu/cb_db_extent.h` (zero-payload `0xC0001000` NOP after a CB write, next dword
width low16 / height high16).

**Reference sweep.** `python3 tools/ref_search.py 'CB_COLOR0_CMASK cb_db_extent'
'CB_COLOR0_BASE width height NOP hint'` reports NOT COVERED for both phrases by all 21 checkouts
(ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT, Ryty, bbport, fpPS4,
liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
resogun-recomp, shadPS4, uplift, vulkan-ps4). No upstream code was copied.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| B77 (bands part): tutorial white/black bands; target `0x1f7568000` rendered at wrong extent | Named targets were all created at 1920x1080, but the guest target is logically 1215x1080 (CB pitch 1280 / slice 1088 are padding) and its sampled `T#` is 1215x1080 | guest NOP extent hint after `CB_COLOR0_CMASK` (`0x31F..0x322`) | **bands fixed (pg)**; alternating white/sparse frames remain open | `parseCbExtentHint` + `cb_extents` + renderer target extent; viewed `/tmp/b77cap/flip-1280,1360,1400.png` full board/tutorial no bands; clean `work/logs/pg_ok.log` exit 0, `out/frames/pg_ok/`; `tests/test_pm4_walk` passes |
| B77 (remaining): alternating pure-white/sparse frames on the tutorial screen | Each sampled 20 flips alternates between full scene and mostly-white/sparse frames; page/present or overlay cause not yet found | page/present or guest overlay path | open (pg) | `/tmp/b77cap/flip-1300,1320,1340,1380,1420.png`; `out/frames/pg_ok/` colour counts (pure white at 1300,1380,1400,1460; rich at 1320-1360,1420-1440) |
| Guest flow: intermittent stall after the 52 s Cross | Some runs stop polling the pad at the world-map/tutorial load; passing runs had 8 refused qsort calls, stalled runs 0. The 24-float qsort input at `0x407476d0` is already sorted ascending; trigger not found | guest call lock/qsort timing | open (pg) | `work/logs/pg_ok.log` passes with 8 refusals; earlier `b77_verify1/nodump95/stage` stalled with 0 |




## (ph) — per-thread guest-call guard for the GNM submission path

**Reference files.** None; the guard is this harness's own invariant. No upstream code was copied.

**Reference sweep.** `python3 tools/ref_search.py 'guest callback re-entrancy guard thread local'
'qsort comparator call guest from GNM submission'` reports NOT COVERED for both phrases by all 21
checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT, Ryty, bbport,
fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
resogun-recomp, shadPS4, uplift, vulkan-ps4).

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Guest callback refused during another thread's GNM submission | `t_guest_call_locked` in `src/boot/boot.c:1088` was a process-wide `volatile int`; while one thread ran `gnm_retire()` every other thread's `p2_hle_call_guest()` returned 0 with `[guest-call] refused` (tutorial qsort comparator `0x407476d0`, 8 times in `work/logs/pg_ok.log`) | guest-call boundary (`p2_guest_call_lock`, `p2_hle_call_guest4`) | **fixed (ph)**: guard is now `__thread`, so same-thread submission callbacks are still refused and other threads run | `work/logs/ph_final.log` exit 0, 1,449 translated flips, 0 refused lines, stick 72/76 s; `work/logs/ph_trace.log` shows `[ph-qsort] comparator 0x407476d0 called` (probe removed) |
| B77: alternating pure-white/sparse tutorial frames | Still open: sampled flips alternate full board (360k-851k colours) and 1-colour white `ffffffff`; the guard fix does not remove it | page/present or guest overlay path, tutorial draw trace | open (ph) | `out/frames/ph_final/flip-1280..1420.png`; `python3 tools/frame_compare.py out/frames/ph_final --against out/frames/reference` median 156 colours, ratio 0.115 |
| Tutorial phase at 2.87 flips/s | Still open: last 16 flips median 348.1 ms, longest submission 424.6 ms (803 draws) | translated draw cost / submit path | open (ph) | `work/logs/ph_final.log` summary |
| Intermittent stall after the 52 s Cross | Still open: two early attempts stopped polling the pad at the 52 s Cross; the clean run reached 76 s (4219 pad reads) | guest flow / timing | open (ph) | `work/logs/ph_run1.log`, `work/logs/ph_run3.log`; `work/logs/ph_final.log` passes |


## (pi) — B77 root cause: PM4 NOP payload framing and shader-bind slot size

**Reference files.** `third_party/refs/shadPS4/src/core/libraries/gnmdriver/gnmdriver.cpp:94-108`
(`WriteNop<N>` writes one type-3 NOP header with count `N-1` plus `N` body dwords),
`:1876-1909` (`sceGnmSetPsShader`: requires size > 0x27 and writes `WriteNop<11>`),
`:2026-2056` (`sceGnmSetVsShader`: requires size > 0x1c and writes `WriteNop<11>`);
`third_party/refs/shadPS4/src/video_core/amdgpu/pm4_cmds.h:44-56` (count field is payload
dwords - 1) and `:230-237` (`PM4CmdNop::data_block`). No upstream code was copied; the
reference packet layout was matched against the guest's own dumped DCB bytes (the guest's next
packet starts at +40 dwords after a PS bind and +29 after a VS bind).

**Reference sweep.** `python3 tools/ref_search.py 'PM4 NOP packet payload count shader bind WriteNop'
'GNM SetPsShader 160 byte command buffer NOP padding'` reports NOT COVERED for both phrases by
all 21 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT, Ryty,
bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu,
peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4).

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| B77: alternating pure-white/sparse (and rare black/rainbow) tutorial frames | Shader-bind slots are 40 dwords (PS, 160 bytes) and 29 dwords (VS, 116 bytes) because the driver writes one NOP packet with 11 body dwords; `gnm_emit_nops` wrote 11 separate zero-count NOP headers, leaving the last slot dword stale, and `Pm4Walker::next` treated NOP as one dword, decoding the stale word (and NOP inline-data bodies) as packets that swallowed real `SET_SH_REG` 0x4c/0x08 binds | PM4 type-3 framing (`gpu/command_processor.cpp:270-285`), shader-bind emitter (`src/runtime/modules/libgnmdriver.c:15936-15998`), parity dump walker (`:15576`) | **fixed (pi) guest-verified** | `tests/test_pm4_walk.cpp`; clean `work/logs/pi_final.log` exit 0; 175 consecutive flips `out/frames/pi_final/flip-1260..1434.png` all lit with 0 white/sparse frames; `tools/frame_compare.py` median 6,647 colours, 100.0 % lit, ratio 0.205 |
| Early-startup draws with PS `0x6001f7d1fe00` refused | Now decoded real draws because NOP inline-data bodies are skipped correctly; pixel shader uses SMRD `s_load_dwordx8` (opcode 3), not yet lowered by the shader translator | shader translator SMRD coverage (B71) | open (pi); 157 draw refusals before the 18 s pad input, no effect on tutorial flips 1260-1434 | `work/logs/pi_final.log:1670-1987` |
| Intermittent stall after the 52 s Cross | Still intermittent: some runs stop polling at the 52 s Cross; the clean pi run reached 76.004 s with stick input `(255,128)` | guest flow / timing | open (pi) | `work/logs/pi_final.log:2573,2600`; earlier stalled runs `pi_v2`/`pi_v3` stopped at flip 1218 |
| B63: every text run loses its first capital | Unchanged: guest text layout emits no quad for the first capital of each uppercase run | guest glyph/run-split emit | open; unchanged (pi) | `docs/BOOTLOG.md` ph; tutorial dialogue frames `flip-1260,1280,1300` still show the missing cells |


## (pj) — fragment SMRD scalar loads, multi-image T# binding and linear R8 surfaces

**Reference files.** `third_party/refs/shadPS4/src/shader_recompiler/frontend/decode.cpp:650-705`
(SMRD fields: sbase in SGPR pairs, sdst, opcode, immediate offset bit 8, offset bits 0..7),
`frontend/translate/scalar_memory.cpp:51-92` (S_LOAD_DWORD* reads the 64-bit guest address at
sbase*2; S_BUFFER_LOAD_DWORD* reads the V# at sbase*2), `frontend/translate/vector_memory.cpp:700-725`
(IMAGE_SAMPLE T# = srsrc*4, S# = ssamp*4), `video_core/amdgpu/resource.h:16-55` (V# base/format)
and `video_core/amdgpu/tiling.h:90,109` (tile 8 DisplayLinearAligned and 31 DisplayLinearGeneral).
No upstream file was copied; the lowering is the port's own SPIR-V module builder.

**Reference sweep.** `python3 tools/ref_search.py 's_load_dwordx8 SMRD opcode 3 shader translate'
'SMRD s_load_dwordx4 s_load_dwordx8 buffer descriptor'` reports NOT COVERED for both phrases by
all 21 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT, Ryty,
bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu,
peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4).

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Early-startup draws of PS `0x6001f7d1fe00` refused for unsupported SMRD `s_load_dwordx8` | The fragment program uses `S_LOAD_DWORDX8` (opcode 3) plus `S_LOAD_DWORDX4`, `S_BUFFER_LOAD_DWORDX4` and three IMAGE_SAMPLE T# windows; the translator had no generic fragment scalar-load lowering, one-image-per-draw binding, or 64-dword uniform block. `gpu/shader_translator.cpp:1165-1255,980-1065` lowers immediate-offset S_LOAD/S_BUFFER_LOAD windows to `GcnScalarLoad` slots and records `GcnImageBinding` (srsrc/ssamp -> bindings 1,3,4,5); `gpu/command_processor.cpp:915-1045` resolves guest memory/V# per draw and binds all windows; `gpu/renderer.cpp:55-90,1350-1800` adds six bindings, 256-byte UBOs, four texture slots and sampled-target arrays. T#0/T#1/T#2 are linear R8 UNORM surfaces, so `gpu/guest_texture.cpp:130-235` and `gpu/command_processor.cpp:1440-1490` add linear R8 detile/upload (`detileGuestImageR8`, `VK_FORMAT_R8_UNORM`) | shadPS4 scalar_memory/decode/vector_memory/resource/tiling references; renderer descriptor set layout | **fixed (pj)**, `implemented`, `unit-tested`, `integration-tested`, `guest-verified` | `tests/test_shader_cache` synthetic S_LOAD_DWORDX8 x2 + S_LOAD_DWORDX4 + S_BUFFER_LOAD_DWORDX4 + 3 IMAGE_SAMPLE test passes; clean `work/logs/pj_final.log` exit 0: 1,538 flips, 0 `s_load_dwordx8 is not supported`, 0 `pixel shader 0x6001f7d1fe00`, 0 `[draw] guest-program draw refused`, 0 `[resources]`, 0 `[draw] guest-program draw:`, 0 `[guest-call] refused`; 252,896 draws decoded |
| Tutorial frame quality after enabling the new draws | Verified no regression: 279 consecutive flips 1260-1538 all lit/detailed (0 white/sparse frames, min 21,048 colours, max 6.87 % white, 100.0 % bright), matching pass pi's profile (min 21,036, max 6.87 %, 100.0 %) | renderer multi-image and R8 upload paths | **verified clean (pj)** | `out/frames/pj_final/flip-1260..1538.png`; `tools/frame_compare.py` A 295 frames, median 7,031 colours, best 7,486, 100.0 % lit, ratio 0.194 vs reference median 1,362 |
| Intermittent stall after the 52 s Cross | Still open: the 125 s pj attempt stopped progressing after the 52 s Cross at flip 1244, while the 165 s run reached all 17 scripted steps through stick 72/76 s (flip 1,538) | guest flow / timing | open (pj) | `work/logs/pj_final.log`; shorter 125 s run ended before tutorial window |
| Tutorial phase at ~2.13 flips/s; B63 first text cell; remaining GCN/tiling/format gaps; real PSN catalog | Still open: tutorial last 16 flips median 470.2 ms (2.13 flips/s), B63 unchanged, no real PSN session | translated draw/submit cost, guest text layout, shader/texture coverage, PSN | open (pj) | `work/logs/pj_final.log` summary; `docs/BOOTLOG.md` pi/pj |

## (pk) — scripted pad timeline and repeat-edge determinism

`python3 tools/ref_search.py 'scripted pad hold repeat frame input timeline'
'P2_PAD_SCRIPT deterministic press release edge input script'` reports **NOT COVERED** by all
21 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT, Ryty, bbport,
fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu,
peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4). The root cause and fix are in the
guest's own input code (`work/disasm/load0.txt`: `0x405efbb0` -> `0x405f09b0` D-pad keydown;
`0x405f08b0` repeat loop with `0x40623f40` thresholds 17 updates; `0x402f73f0` menu dispatch
`0x402f7408` vs `0x402f7426`) and Symphony's scripted-input overlay; no upstream code was
copied.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Intermittent 52 s startup stall (pass pj: 125 s run stuck at flip 1244; 165 s run reached tutorial) | The 400 ms D-pad Up hold in the script needed the guest's 17-update key-repeat to move STORE -> SINGLE PLAYER. On a slow/loaded host the hold saw only 9 guest reads, so the repeat did not fire and the 33 s Cross took `0x402f7426` (+0x48=3, Multiplayer) instead of `0x402f7408` (+0x48=2, Singleplayer); at the 52 s Cross the multiplayer path enters `StartCustomMatchGameSearch` (`0x40327d61`, `0x40329c75`) and `CPopNetOrbis` waits for state 7 / `sceNpMatching2SearchRoom` callbacks that are not implemented. Repro `work/logs/pk_repro_load2.log:1986-1994`; historical `work/logs/pi_v2.log:40188-40202`, `:37575-37578` | scripted timeline; guest input repeat; NpMatching2 only for multiplayer route | **fixed (pk)**, `implemented`, `unit-tested`, `integration-tested`, `guest-verified` | `src/runtime/modules/p2input.c:123-214` tracks step edges and adds a release read between queued presses; `p2_input_report()` marks only the reported step; 32-step cap (`modules.h:523`); updated 18-step script uses two 200 ms Up taps `31000:10,31200:0,31600:10,31800:0`; clean runs `work/logs/pk_run1.log`, `pk_run2.log`, `pk_run3.log` all exit 0, `0x402f7408` state 3, all 18 steps through stick 76.08/76.44/76.15 s, 0 refused/SMRD; loaded fixed check `work/logs/pk_repro_fix_load.log` still `0x402f7408` |
| Tutorial frame quality after pass pj | Verified no regression: 208 frames in `out/frames/pk_final` (192 tutorial flips 1260-1451 + 16 frames), 0 white/sparse, minimum 18,806 colours at 320x180 (pj 18,803), max 6.29 % white >=240 (pj 6.29 %), min 97.8 % bright (pj 97.7 %); frame_compare vs pj_final median 8,142 vs 8,423 colours (ratio 0.967), 99.8 % lit both | renderer/tutorial path unchanged | **verified clean (pk)** | `tests/test_input_script.c:50-61,162-195` pass; `tools/frame_compare.py out/frames/pk_final --against out/frames/pj_final` and `--against out/frames/reference`; viewed `out/frames/pk_final/flip-1320.png` |
| Tutorial phase ~2.12 flips/s; B63 first text cell; remaining GCN/tiling/format gaps; real PSN catalog; multiplayer NpMatching2 callbacks | Still open: tutorial last 16 flips median ~472 ms, B63 unchanged, no real PSN session, no `libSceNpMatching2` callback delivery for the Multiplayer branch | translated draw/submit cost, guest text layout, shader/texture coverage, PSN, NpMatching2 module | open (pk) | `work/logs/pk_run1.log` summary; `docs/BOOTLOG.md` pj/pk |

## (pl) — 2026-12-16 — tutorial texture caches, content hash and submission epoch

**Reference sweep.** `python3 tools/ref_search.py 'BC3 texture cache hashed validation LRU'
'pipeline state shader register shadow cache'` reports NOT COVERED for both phrases by all 21
checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT, Ryty, bbport,
fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu,
peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4). The cache-capacity, epoch and
shadow-maintenance fixes are local implementations; no upstream code was copied.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Tutorial flip cadence ~2.12 flips/s (last-16 median 472.3 ms, pass pk) | The (oy) 8-entry FIFO BC3/renderer caches thrash on the tutorial's 23 distinct BC3 descriptors (2,576 new entries / 2,568 evictions, 13.78 s detiling, 28.5 s texture work in diag2); slow byte-chain FNV hash and per-draw `updatePipelineState` shadow-map rebuild add host cost | BC3/renderer cache capacity + LRU, fast content hash, submission epoch, direct pipeline-register maintenance | **fixed (pl)**, `implemented`, `unit-tested`, `integration-tested`, `guest-verified` | `gpu/command_processor.cpp:1361-1440` (64-entry/512 MiB LRU), `gpu/renderer.cpp:1989-2009` (64-entry LRU), `gpu/guest_texture.cpp:351` (`guestTextureHash`), `gpu/command_processor.cpp:1105-1115` (submission epoch), `writeShReg` `:1609-1660`; `tests/test_guest_texture.cpp`, `tests/test_gpu_stream.c` pass; clean runs `work/logs/pl_run1/2/3.log` last-16 medians **188.4/203.2/185.2 ms (5.31/4.92/5.40 flips/s)** vs pk 472.3 ms (2.12 flips/s), 1,736/1,731/1,740 flips, 0 refused/SMRD/PS/draw/resource errors, state 3 `0x402f7408` |
| Remaining tutorial host cost: shader translation, draw submission, decode, texture/hash | After (pl) the diag4 378,532-draw run still spends shader 10.72 s, draw 8.01 s, decode 26.65 s, texture 7.27 s and hash 6.47 s over 125 s; last-16 median ~185-203 ms | GCN shader translation/caching, draw-loop batching, PM4 decode | open (pl); next profile target | `work/logs/pl_diag4.log`; `docs/BOOTLOG.md` (pl) attribution |
| Frame quality after (pl) | Whole-capture median is phase-mix dependent (faster runs capture 472-481 tutorial flips vs pk 192); the menu-to-tutorial fade is captured at shifted flips (1305-1321) because it is time-driven | renderer/tutorial path unchanged | **verified no tutorial-board regression (pl)** | `python3 tools/frame_compare.py out/frames/pl_final --against out/frames/pk_final` and `--against out/frames/reference`; 320x180 sweep after fade: 0 white/sparse, 0 outliers in all 3 runs (run 1 1322-1736 min 15,350/median 32,184 colours; run 2 1319-1731 min 9,438/median 32,167; run 3 1318-1740 min 9,438/median 32,192; max white 6.30 %, min bright 96.1 %); viewed fade/board frames `flip-1309,1310,1315,1320,1322,1325,1340,1400,1451.png` |
| B63: first capital of each upper-case text run is missing; exploratory run3 startup VS-refusal burst; remaining GCN/tiling/format gaps; real PSN catalog; NpMatching2 callbacks | B63 unchanged; one exploratory run (`work/logs/pl_run3_failed.log`) hit 118 refused placeholder VS `0x6001fcffff00` draws and 2,124 V# record-count failures before the first presented flip, while its clean replacement run had 0; no PSN session or NpMatching2 callback delivery | guest text layout; shader/texture coverage; PSN; NpMatching2 module | open (pl) | `work/logs/pl_run3_failed.log`; `work/logs/pl_run3.log`; `docs/BOOTLOG.md` (pl) |

## (pm) — 2026-12-16 — B63 fixed: `_Iswctype` uses Dinkumware class numbers

**Reference sweep.** `python3 tools/ref_search.py 'iswctype wctype character class Dinkumware
ctype' 'XML parser uppercase character text buffer iswctype'` reports NOT COVERED for both
phrases by all 21 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework,
RyGT, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack,
orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4). The Dinkumware
class-number fix is a local implementation; no upstream code was copied.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| B63: first capital of each uppercase text run missing | `_Iswctype(wc, desc)` in `src/runtime/modules/libc.c` treated `desc` as a BSD bitmask (`P2_CT_U=0x01`, `P2_CT_S=0x08`), so descriptor `9` (`_U|_S`) returned true for every uppercase letter. The guest XML parser `FUN_005d9990` calls `_Iswctype(wc, 9)` at `0x405d9ca9`/`0x405d9eac` as a whitespace test (48 calls, all descriptor 9) and diverted capitals out of the text buffer before the localization map and label WString were built (`Complete every level in the Peggle Institute` -> `omplete every level in the eggle nstitute`; `©2014 Electronic Arts Inc.` -> `©2014 lectronic rts nc.`; `Play` -> `lay`). The stripping function is not in the label-text-prep layer. | guest XML/localization parser; `_Iswctype` class-number ABI | **fixed (pm)**, `implemented`, `unit-tested`, `integration-tested`, `guest-verified` | `src/runtime/modules/libc.c:2320-2364` (`h_iswctype` Dinkumware class numbers 1..12; 9 = space; old BSD `g_ctype`/`P2_CT_*` removed); `tests/test_libc_exports.c:140-171` (`test_iswctype_uses_dinkumware_class_numbers`, NID `0x0B25ECDA5FF590D0`); build warning-clean, ctest 43/43, `libc_exports` 5 tests; clean runs `work/logs/pm_run1/2/3.log` last-16 medians **194.6/193.0/194.6 ms (5.14/5.18/5.14 flips/s)**, 1,725/1,726/1,723 flips, 0 refused/SMRD/PS/draw/resource errors; title `flip-1260.png` `SINGLE PLAYER` vs `pl_final` `iNGLE LAYER` (11,131 pixels differ >30 in title text region); tutorial `flip-1354.png` `HI! I'M BJORN! LET'S PLAY PEGGLE!` vs `pl_final/flip-1358.png` `i! 'M JORN! ET'S PLAY EGGLE!` (13,044 pixels differ >30 in dialog text region) |
| Frame quality after (pm) | Whole-capture median is phase-mix dependent (faster runs capture 464-467 flip frames vs pk's 192); the menu-to-tutorial fade is time-driven and captured at shifted flips | renderer/tutorial path unchanged | **verified no tutorial-board regression (pm)** | `python3 tools/frame_compare.py out/frames/pm_run1 --against out/frames/pk_final` and `--against out/frames/reference` (plus runs 2/3); against `pk_final`: best 9,095/9,118/9,119 vs 9,083 colours, lit 100.0 % vs 99.8 %; against reference: best 7,505/7,509/7,501 vs 1,457, colour ratio 0.290/0.290/0.291; 320x180 sweep after fade: 0 white/sparse, 0 outliers in all 3 runs (run 1 1322-1725 min 28,999/median 32,276 colours; run 2 1322-1726 min 18,912/median 32,293; run 3 1322-1723 min 18,912/median 32,266; max white 6.30 %, min bright 96.1 %); viewed title `flip-1260.png` and tutorial `flip-1354.png` from all runs |
| Remaining: intermittent startup placeholder-VS refusal burst; tutorial host cost; GCN/tiling/format gaps; real PSN catalog; NpMatching2 callbacks | One exploratory run1 attempt hit 2,642 refused placeholder VS `0x6001fcffff00` draws and 323,894 V# record-count failures before the first presented flip (0 guest-call/SMRD/PS errors), while the clean replacement run had 0; after (pl) the diag4 run still spends shader 10.72 s, draw 8.01 s, decode 26.65 s, texture 7.27 s and hash 6.47 s; no PSN session or NpMatching2 callback delivery | shader/texture coverage; PSN; NpMatching2 module | open (pm); next profile target | `work/logs/pm_run1.log`; `docs/BOOTLOG.md` (pm); `work/logs/pl_diag4.log` |

## (pn) — 2026-12-16 — 64-bit direct-pool address resolver no longer truncates to the guest heap

**Reference sweep.** `python3 tools/ref_search.py 'GPU address resolver 64-bit pool address heap
fallback truncation' 'gpu address resolve direct memory heap low 32 bits'` reports NOT COVERED
for both phrases by all 21 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL,
PopCapFramework, RyGT, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm,
opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4). The
fix is a local implementation; no upstream code was copied.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Intermittent startup placeholder-VS refusal burst (`VS fail vs=0x6001fcffff00`, `VS code` = host heap bytes) | `gnm_gpu_resolve` (`src/runtime/modules/libgnmdriver.c:16432`) fell back to `p2_heap_resolve_gpu((uint32_t)gpu_addr, len)`. The VS trampoline body at `0x6001fcffff08` is 248 bytes before the type-3 pool's mapped end (`0x7d000000` from `0x600180000000`), so the 4096..256-byte probes fail `p2_direct_resolve`; the truncated word `0xfcffff08` then matched a guest-heap block with the same low 32 bits, returning host pointer-table bytes (`work/logs/pn_burst/wo_e_4.log`), `libtinfo` code (`work/logs/pn_burst/xi_10.log`) or zeros (`work/logs/pn_burst/xf_4.log`) instead of the guest body. The guest's own `libc.memcpy` from `0x4091a558` (caller `0x3a6837`) writes the body correctly; watchpoints caught no stray writer. | direct-memory pool resolution; guest-heap low-32 matching | **fixed (pn)**, `implemented`, `unit-tested`, `integration-tested`, `guest-verified` | `src/runtime/modules/libgnmdriver.c:16432-16449` (64-bit address -> `p2_direct_resolve` only; NULL falls through to the shrinking probe; 32-bit -> pool then heap); `tests/gnm_test_hooks.h` + `tests/test_gnm_resolve.c` (`gnm_resolve`, `tests/CMakeLists.txt`); `src/runtime/modules/libkernel.c:1357` `h_pthread_cond_timedwait` absolute-timespec handler + `tests/test_pthread.c`; build warning-clean, ctest 44/44; 8 clean 125 s runs `work/logs/pn_run1..8.log` last-16 medians **199.6/186.3/181.5/180.4/189.0/189.0/194.5/188.8 ms (5.01/5.37/5.51/5.54/5.29/5.29/5.14/5.30 flips/s)**, 0 refused/SMRD/PS/draw/V#/resource errors, state 3 via `0x402f7408`, scripted stick 76.0-76.1 s; 8/8 frame compares ratio 0.289-0.291 at 100.0 % lit; 320x180 sweep 0 white/sparse and 0 outliers after the fade; title/tutorial capitals intact |
| Frame quality after (pn) | Whole-capture median depends on the time-driven fade position and tutorial overlay phase; the fade shifts between flips 1305 and 1325 | renderer/tutorial path unchanged | **verified no tutorial-board regression (pn)** | `python3 tools/frame_compare.py out/frames/pn_run1..8 --against out/frames/reference`: port best 7,497-7,526 vs reference 1,457, median 4,686-4,712 vs 1,362, lit 100.0 % both, colour ratio 0.289-0.291 (pm 0.290-0.291); 320x180 sweep after fade: 0 white/sparse, 0 outliers in all 8 runs (min 18,901-24,972, median 32,237-32,278, max white 0.88-6.30 %, min bright 96.0-96.1 %); viewed `pn_run1/flip-1260.png` (`SINGLE PLAYER`, `MULTIPLAYER`, `STORE`, `NEW!`, `BACK`, `SELECT`) and `flip-1354.png` (`HI! I'M BJORN! LET'S PLAY PEGGLE!`); run 4's final `flip-1750.png` was truncated by the 125 s capture cut-off and skipped |
| Early `[boot] SIGSEGV` at guest `0x18317` after `_ZdlPv` | Separate open blocker: `[boot] SIGSEGV: address 0x0 ... rip 0x40018317 (guest 0x18317)`, `rdi=0xdddddddddddddddd`, after `_ZdlPv`; not reconstructed by the resolver and not fixed in (pn) | guest startup / delete path | **open (pn)** | `work/logs/pn_burst/run1.log` (and run2..run5 in that burst) |
| Remaining: tutorial host cost; GCN/tiling/format gaps; real PSN catalog; NpMatching2 callbacks | The (pl) diag4 profile still spends shader 10.72 s, draw 8.01 s, decode 26.65 s, texture 7.27 s and hash 6.47 s over 125 s; no PSN session or NpMatching2 callback delivery | shader/texture coverage; PSN; NpMatching2 module | open (pn); next profile target | `work/logs/pn_run1.log`; `docs/BOOTLOG.md` (pn); `work/logs/pl_diag4.log` |

## (po) — 2026-12-16 — early startup SIGSEGV at guest 0x18317 fixed at the network bind layer

**Reference sweep.** `python3 tools/ref_search.py 'PopNet PopNetCore use after free global wrapper
delete' 'sceNet bind EADDRINUSE port already in use emulator' 'SO_REUSEPORT emulator socket bind
port conflict' 'RakNet SocketLayer Startup bind failed port' 'PopNet error path delete wrapper
without clearing global' 'UDP fixed port multi instance emulator reuse port'` reports NOT COVERED
for all six phrases by all 21 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL,
PopCapFramework, RyGT, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm,
opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4). The
fix is a local implementation; no upstream code was copied.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Early `[boot] SIGSEGV` at guest `0x18317` after `_ZdlPv` | The guest's PopNet startup builds its 0x48-byte platform wrapper (`0x4001192a`), stores it in global `0x40c53270` (`0x40011942`), and when `CPopNetCore+0xf8 == 1` (`0x40011946`) tears it down and deletes it at `0x4001195f` without clearing the global (the normal release path at `0x40013bcb` clears it). The state becomes 1 when the platform startup call `vtable+0x10` (`0x406423f0`) fails (`Startup failed. Reason=%i`, `0x4001883a`); the observed failure is `libScePosix.bind` returning `EADDRINUSE` for the RakNet P2P UDP socket on `0.0.0.0:3658` when another p2boot instance or host program holds the port. The next PopNet update reads the dangling global, loads `[freed+0x28]` = `0xdddddddddddddddd` (heap poison `P2_POISON 0xDD`), and faults at `0x40018317`. | `libSceNet`/`libScePosix` socket layer (`src/runtime/modules/libnet.c`) | **fixed (po)**, `implemented`, `unit-tested`, `integration-tested`, `guest-verified` | `src/runtime/modules/libnet.c` `h_net_socket` sets `SO_REUSEADDR`/`SO_REUSEPORT` on P2P socket types (6/10); `h_posix_bind` shares the port on `EADDRINUSE` for datagram sockets or falls back to an ephemeral host port; `tests/test_libnet.c` pins both cases; reproduced before the fix by holding UDP 3658 (`[net] bind(fd 3) -> Address already in use`, `[po] delete ... (GLOBAL)`, exit 139, rip `0x40018317`, 15,735,776 calls); after the fix a held port logs `[net] bind(fd 3) -> 0 (ephemeral port)` and exits 0, two concurrent p2boot instances both bind and exit 0; build warning-clean, ctest 44/44; 3 clean 125 s runs `work/logs/po_run1/2/4.log` last-16 medians **198.4/195.3/183.6 ms (5.04/5.12/5.45 flips/s)**, 0 refused/SMRD/PS/draw/V#/resource errors, state 3 via `0x402f7408`, scripted stick 76.0-76.1 s; frame compare ratio 0.289-0.291 at 100.0 % lit; 320x180 sweep 0 white/sparse after the fade; capitals intact |
| Frame quality after (po) | Whole-capture median depends on the time-driven fade position and tutorial overlay phase; the fade shifts between flips 1300 and 1323 | renderer/tutorial path unchanged | **verified no tutorial-board regression (po)** | `python3 tools/frame_compare.py out/frames/po_run1 out/frames/po_run2 out/frames/po_run4 --against out/frames/reference`: port best 7,505-7,588 vs reference 1,457, median 4,683-4,712 vs 1,362, lit 100.0 % both, colour ratio 0.289-0.291; 320x180 sweep after fade: 0 white/sparse in all 3 runs (min 18,900-18,952, median 32,248-32,342, max white 6.30 %, min bright 96.0-96.1 %); viewed `po_run1/flip-1260.png` (`SINGLE PLAYER`, `MULTIPLAYER`, `STORE`, `NEW!`, `BACK`, `SELECT`) and `flip-1354.png` (`HI! I'M BJORN! LET'S PLAY PEGGLE!`) |
| Remaining: tutorial host cost; GCN/tiling/format gaps; real PSN catalog; NpMatching2 callbacks; latent guest delete-without-clear | The (pl) diag4 profile still spends shader 10.72 s, draw 8.01 s, decode 26.65 s, texture 7.27 s and hash 6.47 s over 125 s; no PSN session or NpMatching2 callback delivery; the guest's `0x4001195f` path still deletes the wrapper without clearing global `0x40c53270` if another startup failure sets `CPopNetCore+0xf8=1` | shader/texture coverage; PSN; NpMatching2 module | open (po); next profile target | `work/logs/po_run1.log`; `docs/BOOTLOG.md` (po); `work/logs/pl_diag4.log` |

## (pp) — 2026-12-16 — tutorial-to-gameplay transition is input-driven; scripted-input timeline cap and axis reset fixed

**Reference sweep.** `python3 tools/ref_search.py 'P2_PAD_SCRIPT 32 step limit scripted input
timeline' 'scripted pad input step capacity truncation' 'scripted input analog stick axis reset
button step'` reports NOT COVERED for all three phrases by all 21 checkouts (ChonkyStation4,
EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT, Ryty, bbport, fpPS4, liborbis,
obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp,
resogun-recomp, shadPS4, uplift, vulkan-ps4). The fix is a local implementation; no upstream
code was copied.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Tutorial stops at the stick prompt in the po 125 s runs and no ball is fired | The po 18-step script ends at 76 s with the left stick at (255,128); the tutorial is waiting for a Cross press after `PRESS X TO FIRE.`; this is input-driven, not an emulator fault | scripted pad input | **verified input-driven (pp)** | `work/logs/pp_explore1.log` (210 s, `P2_FLIP_EVERY=10`): Cross presses after 80 s advance `HIT ALL ORANGE PEGS TO WIN!` -> `AIM WITH THE LEFT STICK.` -> `PRESS X TO FIRE.` and fire the ball; `work/logs/pp_test.log:2242` gate write `0x402f7408`, `:2245` screen switch `state(0x220)=3` `SingleplayerModeState` `+0x118=0x9`; `out/frames/pp_test/flip-1400,1500,1590..1630.png` show the dialog, the `HIT ALL ORANGE PEGS TO WIN!` board, then live gameplay (`BALLJECTOR 9`, `MULTIPLIER x1`, pegs, ball, hit popups) |
| Scripted inputs after step 32 never arrive (first extended run stopped at 142 s, step 32) | `p2_input_parse` (`src/runtime/modules/p2input.c`) capped the script at 32 steps (`s->count < 32u`) and silently dropped the rest; `p2_input_script.seen` was a 32-bit mask | input-script module (`modules.h`, `p2input.c`) | **fixed (pp)**, `implemented`, `unit-tested`, `integration-tested` | `src/runtime/modules.h:516-527` `P2_INPUT_MAX_STEPS 128u`, per-step `seen`; `src/runtime/modules/p2input.c:23-70` parses up to 128 steps; `tests/test_input_script.c:72-94` 40-step spec delivers step 33 at 17,000 ms and the over-cap spec parses exactly `P2_INPUT_MAX_STEPS`; build warning-clean, ctest 44/44 |
| The 80 s Cross resets the 76 s aim to centered (128,128); the first tutorial shot fires straight down | A button-only step carried the centered default axes, so a Cross/release step overwrote the held stick state | input-script module (`modules.h`, `p2input.c`) | **fixed (pp)**, `implemented`, `unit-tested`, `integration-tested`, `guest-verified` | `src/runtime/modules.h:519-524` `has_axes`; `src/runtime/modules/p2input.c:46-53` marks axes only on steps with the suffix; `p2input.c:103-122` `p2_input_time_axes` keeps previous axes on button/release steps; `tests/test_input_script.c:123-138` mixed axis/button/release test; `work/logs/pp_test.log:2360` lstick (255,128) at 152.002 s is held through `:2371` Cross 0x4000 at 160.047 s; `out/frames/pp_test/flip-1590..1630.png` show the ball fired and hitting pegs |
| Frame quality after (pp) | Whole-capture median and cadence depend on host load and the time-driven fade position | renderer/tutorial path unchanged | **verified no white/sparse outlier after the fade (pp)** | `python3 tools/frame_compare.py out/frames/pp_test --against out/frames/reference` (38 `flip-*.png` frames): port 38 frames, 38 coloured, best 7,883, median 5,645, 100.0 % lit, ratio 0.241; reference 240 frames, 233 coloured, best 1,457, median 1,362, 100.0 % lit; 320x180 sweep after the fade (1350-1630): min 21,382 / median 35,465 / max 43,387 colours, max 0.42 % white, min 96.1 % bright, 0 white/sparse; capitals intact in `flip-1260`, `1400`, `1500`, `1590..1630`; last-16 median 385.7 ms under host load (Path of Exile 2 at ~500 % CPU, load 20-24), po clean-load 183.6-198.4 ms, low-load `pp_explore1` 50.7 ms at 19.72 flips/s |
| Remaining: tutorial board completion/results/next level; tutorial/gameplay host cost; GCN/tiling/format gaps; real PSN catalog; NpMatching2 callbacks | The tutorial board is live but not yet cleared (25 orange pegs; the verified run's first shot hit pegs without clearing the board); no results/next-level transition observed yet; the (pl) diag4 profile still spends shader 10.72 s, draw 8.01 s, decode 26.65 s, texture 7.27 s and hash 6.47 s over 125 s; no PSN session or NpMatching2 callback delivery | scripted aim/fire sequence; shader/texture coverage; PSN; NpMatching2 module | open (pp); next measurement | `work/logs/pp_test.log`; `docs/BOOTLOG.md` (pp); `work/logs/pl_diag4.log` |

## (pq) — 2026-12-16 — per-thread range-step fix resolves exit-133; MainWidget input consumer traced; tutorial aim still unresolved

**Reference sweep.** `python3 tools/ref_search.py 'OrbisGamepad observer 0x378 callback' 'MainWidget 0x260 axis event' 'gamepad notification sink 0x178 0x28'` across all 21 checkouts in `third_party/refs/` — all report NOT COVERED. The guest's input chain (OrbisGamepadDriver -> OrbisGamepad -> observer -> GameApp -> MainWidget) is read from the image; no upstream code was copied.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Exit-133 SIGTRAP at guest `0x479875` (host `pthread_mutex_lock` through guest code) | Shared page write-watch single-step state (`g_brk_step_pending`, `g_brk_step_tid`) clobbered by a second thread faulting inside a watched page; the second thread fell through to fatal `SIGTRAP` instead of re-arming | `src/boot/boot.c` breakpoint machinery | **fixed (pq)**, `implemented`, `unit-tested`, `guest-verified` | `src/boot/boot.c:2680-2720` `__thread` state + `p2_range_page_step_set`/`p2_range_page_step_take`; `tests/test_watch_step.c` (ctest `watch_step`) two threads single-step same page, no fault; `work/logs/pp_final.log` exit 133 no longer occurs; build warning-clean, ctest 45/45 |
| Tutorial aim/control does not move the launcher from down-right limit | Scripted axes reach MainWidget (`0x40302800`, vtable `0x40c2ffb8` slot `+0x260`) and are normalized by `0x405f0be0` (deadzone 0.3f) to `(-1,0)` / `(1,0)`. Gate at `0x40ca8330+0x69e` is true (`[frontmgr]` logs: `+0x69e=1`), MainWidget dispatches via `[MainWidget+0x178]->vtable[+0x28]`. The downstream object at `MainWidget+0x178` and its slot `+0x28` are not yet named. Live controller `/tmp/pq_play.py` tested both sticks and D-pad with `P2_PAD_CONTROL`; launcher stays pinned at down-right limit (`work/logs/pq_play.log:1466-1740`, `ball=(1276,225)` constant) | MainWidget consumer (`src/runtime/modules/libpad.c` observer path); game script/state | **open (pq)** | `work/logs/pq_brk_consumer.log` (breakpoints at `0x405d8867` cap 2, stack 12); `work/logs/pq_brk_axisdispatch.log` (breakpoints at `0x40302868`); `work/logs/pq_play.log` (855 frames, score 35,290, BALLJECTOR 3, 13 orange pegs); scripted axis steps past index 32 delivered to guest timestamps (e.g. `156766.041 s`) |
| Frame quality after (pq) | Frame set is tutorial and live gameplay; median colours higher than reference | renderer/tutorial path unchanged | **verified no black/cleared frame** | `python3 tools/frame_compare.py out/frames/pq_play --against out/frames/reference` (855 frames): port 855 frames 855 coloured median 4,702 colours (best 7,505) 100.0 % lit vs reference 240 frames 233 coloured median 1,362 colours (best 1,457) 100.0 % lit, colour ratio 0.290 |
| Remaining: aim consumer at MainWidget+0x178 unnamed; tutorial board completion; host cost; GCN/tiling/format gaps; PSN; NpMatching2 | Breakpoint `[MainWidget+0x178]` and slot `+0x28` needed to name the downstream consumer; compare controlled raw left/right/centered runs to fix sign/inversion and owning layer | MainWidget consumer; game script; pad HLE | open (pq); next measurement | `docs/BOOTLOG.md` (pq); `work/logs/pq_brk_consumer.log`, `pq_brk_axisdispatch.log`, `pq_play.log` |


## (pr) — 2026-12-17 — libc `_FSin`/`_Sin` quadrant selector; gun aim vector rotates

**Reference sweep.** `python3 tools/ref_search.py '_FSin quadrant argument sinf cosf' 'libc _Sin quadrant selector' 'FSin second argument quadrant'`
reports NOT COVERED for all three phrases by all 21 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4). The quadrant semantics were cross-checked against AnyPS5 `core/libs/prx/libc/src/DinkumwareInternals.cpp:826-836` (`_Sin`/`_FSin` return `quadrant != 0 ? cos : sin`); no code was copied.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Launcher pinned: the aim vector at `Gun+0x448/+0x44c` does not rotate | `_FSin(float x, unsigned int quadrant)` / `_Sin(double x, unsigned int quadrant)` take a sin/cos selector in the first integer register; the HLE ignored it and returned sine for both calls, making the rotation matrix at `0x402dd6e2-0x402dd703` non-orthonormal, so `0x402dd831-0x402dd872` collapsed the aim vector | `src/runtime/modules/libc.c` HLE fp exports | **fixed (pr)**, `implemented`, `unit-tested`, `guest-verified` | `src/runtime/modules/libc.c:2633-2669` (`a1 != 0 ? cos : sin`); `tests/test_libc_exports.c:85-117` (quadrant 0/1 for `_FSin` and `_Sin`); build warning-clean, ctest 45/45; `work/logs/pr_trace4.log` at `0x4018de30` shows `(0,1)` -> `(-0.0013,1.0000)` -> `(-0.0039,1.0000)` -> ... -> `(-0.0366,0.9993)` with lstick `(0,128)`; `out/frames/pr_aim3/flip-2050.png` shows the aim line tilted down-left |
| Tutorial board completion and results/next-level transition | Not yet reached: the run stops after the first guided shot / score 6,400; the remaining orange pegs, second shot, results screen and next level are not driven | tutorial script, level clear, results screen | open (pr); next measurement | `work/logs/pr_aim3.log`; `out/frames/pr_aim3` |
| Frame quality after (pr) | Port frame set is tutorial, overlay and live gameplay; median colours higher than reference | renderer/tutorial path unchanged | **verified no black/cleared frame** | `python3 tools/frame_compare.py out/frames/pr_aim3 --against out/frames/reference` (294 frames): port 294 frames 292 coloured median 4,972 colours (best 8,078) 100.0 % lit vs reference 240 frames 233 coloured median 1,362 colours (best 1,457) 100.0 % lit, colour ratio 0.274 |
| Remaining: tutorial board completion; results/next-level transition; host cost; GCN/tiling/format gaps; PSN; NpMatching2 | Goal: 1:1 playable level | gameplay/level script; renderer; PSN | open (pr); next measurement | `docs/BOOTLOG.md` (pr) |


## (ps) — 2026-12-17 — base-vertex vertex-stream slice and buffer-reuse leak fixed; tutorial shot lifecycle guest-verified

**Reference sweep.** `python3 tools/ref_search.py 'VGT_INDX_OFFSET vertex stream prefix copy'
'first_vertex vertex buffer slice' 'vertex buffer reallocation leak Vulkan'` reports NOT COVERED for
all three phrases by all 21 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL,
PopCapFramework, RyGT, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm,
opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4). The fix is
a local implementation; no upstream code was copied.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Run stops at ~98 s with `radv/amdgpu: Not enough memory for command submission` and every later draw fails | The guest streams small quads through a shared vertex buffer and advances `VGT_INDX_OFFSET` (`first_vertex`) for each draw. `tryTranslatedDraw` synthesized indices `first_vertex..first_vertex+index_count-1` but copied the whole prefix `[0, first_vertex+index_count)` from `v.base`; the per-slot vertex buffer grew by 192 bytes on every 6-index draw (stride 32, `first_vertex` advancing by 6) and `drawTranslated` replaced it with `createBuffer` without destroying the previous tracked buffer, leaking ~800 KB per draw. `work/logs/ps_diag3.log`: 800,000 draws -> `buffers=3239 memory=956 MB`; 820,000 draws -> `buffers=11621 memory=4.77 GB`; first failure `target=0x1f9bf8000 indices=6 streams=3/798592/798592/798592` (`vkQueueSubmit` result `-4`). | `gpu/command_processor.cpp` vertex fetch window; `gpu/renderer.cpp` per-slot buffer lifetime | **fixed (ps)**, `implemented`, `unit-tested`, `guest-verified` | `gpu/command_processor.hpp:22-27`, `gpu/command_processor.cpp:30-44,810-825` copy only `index_count` records at `first_vertex * stride` and synthesize indices `0..index_count-1`; `gpu/renderer.cpp:1496-1505,1518-1523` destroy the old slot vertex/index buffer before replacing it; `tests/test_vertex_window.cpp` (ctest `vertex_window`) pins offset/bytes, record boundary, 64-bit overflow and invalid inputs; build warning-clean, ctest 45/45 before commit (46/46 after); `work/logs/ps_fix1.log` reaches 1,540,000 draws with `buffers=12 memory=659,260,054` and no submit failure; `work/logs/ps_final.log` decodes 944,181 draws with 0 `Translated draw submit failed` and 0 `Not enough memory` lines |
| Tutorial shot lifecycle: aim limits, firing, peg hits, score, second/third shot | The tutorial is input-driven; the scripted pad must dismiss the overlays, hold the stick to each limit, then press Cross to fire. The GPU OOM above stopped the run before the second shot. | scripted pad timeline; aim vector; shot button; ball physics; score | **guest-verified (ps)** | `work/logs/ps_final.log` (timeout 160 s, exit 0): left hold 100-108 s, right hold 110-118 s, Cross at 120032/130156/136118 ms; `work/logs/ps_aimlim.log` (`P2_BREAK_GUEST=0x4018de30 P2_BREAK_HIT_CAP=1024`) clamps the aim vector at `(-0.9735,-0.2285)` for 481 hits and reaches `(+0.9735,-0.2285)` at the right hold end (±103.21° from straight down, 13.21° above horizontal); frames `out/frames/ps_final/flip-2168.png` (left) and `flip-2256.png` (right) show the SUPER GUIDE trajectory at both limits with `PRESS X TO FIRE.`; shots: BALLJECTOR 10 -> 9, score 0 -> 6,940 (flip 2270 -> 2354); BALLJECTOR 9 -> 8, score 6,940 -> 7,060 (flip 2354 -> 2402); BALLJECTOR 8 -> 7, score 7,060 -> 7,100 (flip 2402 -> 2516); frames `flip-2278,2358,2410` show the ball in flight; pegs are removed and hit popups appear |
| Tutorial board completion and results/next-level transition | Not yet reached: the 160 s run leaves orange pegs on the board after three shots; no results or next-level screen is reached | scripted aim/fire sequence; level clear; results screen | open (ps); next measurement | `work/logs/ps_final.log`; `out/frames/ps_final` |
| Frame quality after (ps) | Port frame set is tutorial overlays, aim at both limits, three shots and the post-shot board; median colours higher than reference | renderer/tutorial path unchanged | **verified no black/cleared frame** | `python3 tools/frame_compare.py out/frames/ps_final --against out/frames/reference` (528 frames): port 528 frames 528 coloured median 4,925 colours (best 8,033) 100.0 % lit vs reference 240 frames 233 coloured median 1,362 colours (best 1,457) 100.0 % lit, colour ratio 0.277 |
| Remaining: tutorial board completion/results/next level; tutorial/gameplay host cost; GCN/tiling/format gaps; real PSN catalog; NpMatching2 callbacks | The tutorial board is live and three shots score, but the board is not cleared; no results/next-level transition observed yet; the (pl) diag4 profile still spends shader 10.72 s, draw 8.01 s, decode 26.65 s, texture 7.27 s and hash 6.47 s over 125 s; no PSN session or NpMatching2 callback delivery | scripted aim/fire sequence; shader/texture coverage; PSN; NpMatching2 module | open (ps); next measurement | `work/logs/ps_final.log`; `docs/BOOTLOG.md` (ps); `work/logs/pl_diag4.log` |

## (pt) — 2026-12-17 — scripted-pad controller fixes, guest-pointer readv guard-page check and live input compaction; tutorial cleared to VICTORY and next level

**Reference sweep.** `python3 tools/ref_search.py` was run for the pass's blockers. Sweep 1 (`mincore page_is_mapped guest pointer cache`, `sceAjmBatchStartBuffer input buffer copy`, `guest memory mapping validation munmap`), sweep 2 (`guest memory readable range mincore mprotect guard page`, `PROT_NONE guard page host pointer check memcpy`, `sceAjmBatchStartBuffer input buffer copy`) and sweep 3 (`scripted input step buffer capacity compaction`, `live controller input stream capacity limit`, `input script 128 step cap dropped input`) all report NOT COVERED for every phrase by all 21 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4). The fixes are local implementations; no upstream code was copied.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| HLE guest-range check accepted PROT_NONE guard pages | `p2_hle_guest_pointer` used `mincore()` through `page_is_mapped`, which reports an unmapped or PROT_NONE page as mapped; a guest range that crossed a guard page passed the check and the HLE copy faulted on the guard page. The guest heap has PROT_NONE guard pages. | `src/runtime/modules.c` guest pointer check shared by every HLE buffer; `tests/test_dispatch.c` | **fixed (pt)**, `implemented`, `unit-tested`, `guest-verified` | `src/runtime/modules.c:130-158` replaces the mapping test with `page_is_readable()` using `process_vm_readv` per page and `range_is_readable()` walking the range page by page; `tests/test_dispatch.c:227-270` `test_guest_pointer_mapping` pins a `munmap` hole and a `PROT_NONE` guard page (both rejected) and a readable neighbour (accepted); the fixed runtime is used by every (pt) guest run and the build/tests are green |
| Live scripted-pad stream silently lost input after 128 steps (tutorial appeared softlocked) | The interactive controller appends `+delay:mask[:lx:ly]` steps to `P2_PAD_CONTROL` while it plays; `p2_input_ingest` appended through `input_append`, which stops at `P2_INPUT_MAX_STEPS` (128), and the full buffer silently dropped every later step. `work/logs` from the first (pt) controller runs show `libScePad: control appended ... total 128` and no later Cross presses, so the tutorial stopped taking shots. | `src/runtime/modules/p2input.c` live control ingest; `src/runtime/modules.h` buffer size; `tests/test_input_script.c` | **fixed (pt)**, `implemented`, `unit-tested`, `guest-verified` | `src/runtime/modules.h:516` raises `P2_INPUT_MAX_STEPS` to 512; `src/runtime/modules/p2input.c:83-112` `input_compact()` drops the consumed prefix while keeping the latest overlay, latest axis step, earliest unseen press, `last_step` and `held`; `p2input.c:217-218` compacts before append when full; `tests/test_input_script.c:311-346` streams three capacity cycles and checks the newest axes, a press after capacity and its release; the (pt) runs append 100+ steps (`total 30`, `total 238` etc.) and later Cross/shot presses arrive |
| Scripted-pad controller: held menu Cross fired the first shot; partial stick did not aim; `nozzle_ball()` was the wrong pivot; aims were not aimed at orange pegs | The controller was a hand-written script: the last menu Cross stayed held into gameplay, stick value 160 sat in the aim dead zone, the detected nozzle ball is not the guide-line origin, and shots were not aimed at orange pegs. The `[aim]` breakpoint at `0x2dd470` is only hit for the first ball. | `scripts/play_tutorial.py`; `P2_PAD_CONTROL`; `P2_BREAK_AIM` probe; guide-line pixels | **fixed (pt)**, `implemented`, `guest-verified` | `scripts/play_tutorial.py`: menu selection by highlighted button (`main_menu_sel`, `multiplayer_sub`), no Cross after the menu; aiming from the SUPER GUIDE dot line (`guide_line` PCA over full-size dots), full stick deflection (0/255) at the measured ~39.4 deg/s, fire only after one stationary frame, missed-target penalty (`choose_target`, `misses`); prompt bubbles, shots-left prompts and `AIM` overlay handled; result screen needs the yellow plaque and the bottom blue buttons, VICTORY vs TRY AGAIN by the first-circle checkmark; the guest run `work/logs/pt_final_controller.log` plays the tutorial from boot with 10 aimed shots to clear the board and presses Cross on the VICTORY screen (pad HLE log in `work/logs/pt_final.log`), then the game loads the next level |
| Tutorial board completion, results/VICTORY screen and next-level transition | The tutorial is input-driven and needs a full scripted-pad playthrough; earlier (ps) runs stopped after 3 shots. The celebration banners (EXTREME FEVER, TOTAL POINTS) have a gold banner and were mistaken for a result screen by the first result detector; a single frame with no detected orange peg was mistaken for a clear and parked the controller in a win phase. | `scripts/play_tutorial.py`; scripted aim/fire sequence; level clear; results detection; next-level load | **guest-verified (pt)** | `work/logs/pt_final.log` + `work/logs/pt_final_controller.log`, frames `out/frames/pt_final`: fresh boot -> menu -> tutorial board (25 orange pegs, BALLJECTOR 10) -> 10 aimed shots, board cleared at shot 10 (1 orange peg -> 0), celebration (EXTREME FEVER, LAST SHOT SCORE, BUCKET POINTS, EXTRA BALL POINTS, TOTAL POINTS 168,980, flip 2886) -> VICTORY banner with RETRY/NEXT (flip 2892) -> Cross NEXT ingested at 310765 ms -> next-level board loaded (flip 2910: new level art, BALLJECTOR 10, 6 orange/5 blue pegs) -> controller fires shot 11 on the next level at flip 3216. A full VICTORY screen with FINAL SCORE 161,840 and the CLEAR ALL PEGS checkmark was captured in the earlier fresh run `out/frames/pt_run2/flip-4044..4080`, `work/logs/pt_run2_controller.log` (same tutorial, 14 shots; its NEXT press was a scripted Cross appended to `/tmp/play_control.txt`, ingested at 551848 ms). Remaining limitation: in `pt_final` the controller's cyan prompt detector pressed Cross during the VICTORY fade-in, so the final-score plaque/checkmark frames are from `pt_run2`; the prompt check was then restricted to frames without the result-screen buttons (`bottom_buttons`), committed in `scripts/play_tutorial.py` |
| Remaining: result-screen timing/celebration detection in the controller; tutorial/gameplay host cost; GCN/tiling/format gaps; real PSN catalog; NpMatching2 callbacks | The controller can still press Cross on a result-screen fade-in if a new cyan-like UI is not excluded; the (pl) diag4 profile spends shader 10.72 s, draw 8.01 s, decode 26.65 s, texture 7.27 s and hash 6.47 s over 125 s; no PSN session or NpMatching2 callback delivery | scripted result detection; shader/texture coverage; PSN; NpMatching2 module | open (pt); next measurement | `work/logs/pt_final.log`, `work/logs/pt_final_controller.log`, `work/logs/pt_run2*.log`, `work/logs/pl_diag4.log` |

## (pu) — 2026-12-17 — scripted-pad controller: level-2 peg detection, guide-dot filter and wall-bank fallback; tutorial level 1 cleared again and level 2 reached

**Reference sweep.** `python3 tools/ref_search.py 'guide dot detection color mask peg detection'
'peg shape detection connected components board layout'` reports NOT COVERED for both phrases by all
21 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT, Ryty, bbport,
fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu,
peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4). The fix is a local implementation; no
upstream code was copied.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Controller stuck in flight on tutorial level 2 (`shot not launched -> re-fire Cross` forever) | `guide_line` fell back to any 3 components of 8+ pixels when fewer than 3 full-size dots existed; the level-2 HUD has six fixed 5x6 blue specks that formed a false horizontal guide line during every flight. | `scripts/play_tutorial.py` guide-dot detection | **fixed (pu)**, `implemented`, `guest-verified` | `scripts/play_tutorial.py` `guide_line` fallback requires n >= 100, w >= 10, h >= 10; `work/logs/pu2_controller.log` shows flight phases end and shots 1-8 fire on level 2 |
| Noisy guide-line fit at steep aim angles | The `m[:220, 900:1330]` wheel exclusion removed the first half of the guide line at steep angles, leaving 3-4 dots and a biased PCA fit. | `scripts/play_tutorial.py` `guide_line` | **fixed (pu)**, `implemented`, `guest-verified` | wheel exclusion removed; the dot-size filter rejects the wheel specks; `work/logs/pu2_controller.log` shows 5-12 dots per fit and level 1 cleared in 8 shots |
| Level-2 pegs missed by the fixed hex-grid detector | `grid_pegs` sampled the level-1 hex grid; level-2 pegs sit on curved rails. | `scripts/play_tutorial.py` peg detection | **fixed (pu)**, `implemented`, `guest-verified` | `detect_pegs` finds circular components by peg centre colour (orange 216,44,0; blue 74,134,239; rail blocks 255,147,46 / 79,196,255), `track_pegs` stabilises positions, `choose_target` keeps the target sticky; `work/logs/pu2_controller.log` detects 5 orange pegs on level 2 at flip 5004 and 2 after shot 1 |
| Two level-2 orange pegs behind the rails cannot be hit by direct shots | The pegs at (710, 570) and (1512, 568) sit below the rail arcs; the straight guide line crosses the rail blocks first. | `scripts/play_tutorial.py` aim strategy; level-2 geometry | open (pu); next measurement | `work/logs/pu2_controller.log`: shots 2-6 direct and shots 7-8 wall-bank all miss; run stopped at flip 9024 with 2 orange pegs left |
| Remaining: level-2 clear; tutorial/gameplay host cost; GCN/tiling/format gaps; real PSN catalog; NpMatching2 callbacks | Level 2 is reached and 3 of 5 orange pegs are cleared; the last two need a working bank/reachable angle; the (pl) diag4 profile still spends shader 10.72 s, draw 8.01 s, decode 26.65 s, texture 7.27 s and hash 6.47 s over 125 s; no PSN session or NpMatching2 callback delivery | scripted aim strategy; shader/texture coverage; PSN; NpMatching2 module | open (pu); next measurement | `work/logs/pu2.log`, `work/logs/pu2_controller.log`, `out/frames/pu_final`, `work/logs/pl_diag4.log` |

## (pw) — 2026-12-17 — scripted-pad controller: ballistic guide-trajectory aim, rail-aware ricochet targets, top-band peg detection and result-screen guard

**Reference sweep.** `python3 tools/ref_search.py 'ballistic guide trajectory curve aim' 'guide dot parabola aim prediction' 'peg behind rail ricochet shot'`:

| Pattern | Hits | NOT COVERED by |
| --- | --- | --- |
| `ballistic guide trajectory curve aim` | none | all 21 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4) |
| `guide dot parabola aim prediction` | none | all 21 checkouts |
| `peg behind rail ricochet shot` | none | all 21 checkouts |

The fix is a local implementation in `scripts/play_tutorial.py`; no upstream code was copied.

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Long-range shots miss although the straight-line guide error reads ~0 | The SUPER GUIDE dots sample the gravity-curved ballistic path; a PCA tangent line extrapolated to the peg row lands ~160 px off (`flip-5280.png`: x = 1707 vs parabola 1547), while the quadratic fit predicts the measured ball at (1344, 347) as x = 1349.6 (`flip-5616.png`). | `scripts/play_tutorial.py` `_fit_quad`, `guide_line`, `trajectory_error` | **fixed (pw)**, `implemented`, `guest-verified` | RANSAC quadratic fit over the dots (`y < 760`, 10-13 dots); `work/logs/pw_final_controller.log` shows all 45 shots firing with quadratic pixel errors and tutorial levels 1-3 cleared |
| Rail-shielded orange pegs unreachable by direct or wall-mirror shots | The wall-mirror fallback aimed back into the rail arcs; the pocket pegs sit under the rails. | `scripts/play_tutorial.py` `aim_point`, `rail_mask`, `ray_blocked` | **fixed (pw)**, `implemented`, `guest-verified` | After two direct misses the controller cycles unblocked nearby blue pegs then center-gap throw points; level 2's last orange peg (644, 516) cleared at shot 16, flip 8604-8850 |
| Top-band orange pegs invisible to the detector and controller stalls with 0 pegs | `detect_pegs`/`orange_mask`/`blue_mask` masked `y < 270`; pegs at (710, 240) and (1576, 188) were cut (orange colour is chosen randomly per level load). | `scripts/play_tutorial.py` peg masks | **fixed (pw)**, `implemented`, `guest-verified` | Mask now `y < 110` with only the launcher wheel box excluded; `out/frames/pv_final/flip-8388.png` detects both top pegs; `pw` run detects 9/13/25 orange pegs on levels 2/4/1 |
| VICTORY misread as TRY AGAIN / silent stall after the BUCKET POINTS bonus | `bottom_buttons(im)` alone matched the bonus animation, set `victory_seen`, and the next frame dismissed without pressing Cross even though no Cross was sent. | `scripts/play_tutorial.py` result branch | **fixed (pw)**, `implemented`, `guest-verified` | Branch now requires `result_screen(im)` and dismissal requires `victory_pressed`; `work/logs/pw_final_controller.log` shows three clean VICTORY -> Cross NEXT transitions at flips 4500/8850/13998 |
| Remaining: tutorial level 4+; gameplay/audio/input 1:1; host cost; GCN/tiling/format gaps; real PSN catalog; NpMatching2 callbacks | Tutorial levels 1-3 clear to VICTORY and level 4 loads; the run stops at the 1200 s timeout during level 4 shot 2; average cadence 12.7 flips/s (short of 60 fps), no PSN session or NpMatching2 callback delivery | controller coverage; runtime/GPU optimization; shader/texture coverage; PSN; NpMatching2 | open (pw); next measurement | `work/logs/pw_final.log`, `work/logs/pw_final_controller.log`, `out/frames/pw_final` |

## (px) — 2026-12-17 — scripted-pad controller: atomic control writes, guide-dot colour/geometry fixes, tutorial overlay and banner handling, relative step ordering

**Reference sweep.** `python3 tools/ref_search.py 'scripted pad control line hold release write ordering' 'super guide dot detection trajectory fit' 'tutorial aim overlay left stick prompt'`:

| Pattern | Hits | NOT COVERED by |
| --- | --- | --- |
| `scripted pad control line hold release write ordering` | none | all 21 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4) |
| `super guide dot detection trajectory fit` | none | all 21 checkouts |
| `tutorial aim overlay left stick prompt` | none | all 21 checkouts |

The fixes are local implementations in `scripts/play_tutorial.py`, `src/runtime/modules/p2input.c` and `tests/test_input_script.c`; no upstream code was copied.

**Blocker table (px).**

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Tutorial level 2 board-ready stall | The peg scan ran only when `300 < orange pixel count < 20000`; level 2's orange rail blocks raise the count to ~28,700 px, so `orange`/`blue` stayed empty in tutorial phase and the board-ready check never fired. | none | fixed (unit/guest not yet re-run to level 2) | `out/frames/px_final/flip-7914.png` shows the level-2 board loaded with a guide line; the gate is now 60,000 px (`scripts/play_tutorial.py:693-696`) |
| Tutorial AIM overlay pins the aim at the left limit | The overlay handler held the stick left for 1800 ms; the next guide ran horizontally over the top HUD band (y 30-80), above `guide_line`'s `m[:110]` cut, so the flight phase never saw a guide. | none | fixed | short run `work/logs/px_test_controller.log`: overlay wiggle, then shot 2 at flip 1014 err 3.8 px |
| Scripted-pad relative steps out of order | `p2input.c` appended relative steps without clamping their start to the previous step's end; an out-of-order append could reorder stick holds. | none | fixed | `tests/test_input_script.c` out-of-order relative append test; ctest 46/46 |
| Tutorial level 1 shot waste (10-11 shots, TRY AGAIN at shot 11) | Aim fires at `attempts>=16` with `err<=14 px`; guide noise at the left limit still costs 2-3 shots. | guide-dot fit | open | `work/logs/px_test_controller.log` shot 9 at 12.2 px, 4 orange left |

## (py) — 2026-12-18 — scripted-pad controller: guide-mode at board start, aim-panel left+Cross, aim-side target choice, top-row penalty, near-vertical fire, flight/limit nudges, 0-orange free-ball handling

**Reference sweep.** `python3 tools/ref_search.py 'tutorial aim panel left stick cross aim limit guide' 'extreme fever free balls remaining balls cross victory' 'top row corner peg aim super guide dots'`:

| Pattern | Hits | NOT COVERED by |
| --- | --- | --- |
| `tutorial aim panel left stick cross aim limit guide` | none | all 21 checkouts (ChonkyStation4, EmuFive, GPCS4, Kyty, OrbisGL, PopCapFramework, RyGT, Ryty, bbport, fpPS4, liborbis, obliteration, oosdk_libraries, opengnm, opengnm-stack, orbital-qemu, peggle2recomp, resogun-recomp, shadPS4, uplift, vulkan-ps4) |
| `extreme fever free balls remaining balls cross victory` | none | all 21 checkouts |
| `top row corner peg aim super guide dots` | none | all 21 checkouts |

The fixes are local implementations in `scripts/play_tutorial.py`; no upstream code was copied.

**Blocker table (py).**

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| "AIM WITH THE LEFT STICK" panel left up and the run hung in flight | The aim-phase overlay handler nudged left 150 ms then pressed Cross 550 ms later; the panel only accepts OK while the stick is held left. | none | fixed | `work/logs/px_final_controller.log`: `flip 876: AIM overlay during aim -> left+Cross`, panel cleared, board ready at flip 870/906; `scripts/play_tutorial.py` overlay handlers now send `+0:0:0:128, +80:4000:0:128, +330:0` |
| Level 2 fell back to the stale `[aim]` breakpoint | `guide_mode` only switched on after a guide was detected, and the guide is hidden until the stick moves; `aim` keeps the level-1 angle. | none | fixed | log shows guide-mode targeting from the first ball (`flip 2556: guide=54.2 ... target=(1512,240)`); `guide_mode = True` on board-ready entry |
| Aim at the left/right limit invisible to the guide filter | At ±103° the guide runs along the top bar as ~15 px dots (frames `flip-7062.png`, `flip-4176.png`, `flip-9960.png`); `y<110` cut and `18x18` dot filter drop them. | top-band dot detector | mitigated (nudges off the limit) | `guide absent -> nudge right/left` then `flight guide absent -> nudge` recover within 1-2 s |
| Top-row pegs `(644,186)`, `(1644,128)` on level 2 never hit | They need the guide along the top bar (undetectable); the quadratic fit extrapolates 70-190 px and the bank fallback (`clear/gap`) misses; they are the last 2 orange pegs. | top-band guide detection or a better bank aim | open | `px_final` log: `target (1644, 128) missed (count 3)`, `target (644, 186) missed (count 3)`, `aim cap 24 at 190.2px -> retarget`; run ends aiming at the pair |
| Shot fires wasted at the aim cap | At 24 holds with `|err|>30 px` the controller fired anyway (36-127 px errors). | none | fixed | `aim cap 24 at 132.6px -> retarget`; no cap-fire at >30 px in the run |
| Near-vertical guide (4 dots) never fired | The settle rule required `cnt >= 5`; a -1.8 px settled aim sat 60 flips until it drifted (`px_test` flip 2622). | none | fixed | `px_final`: 7 level-1 shots, errors 0.4-7.1 px, attempts 1-13 |

## (pz) — 2026-12-18 — scripted-pad controller: pink top-bar guide reader, ballistic fit, stable fire rule, blocked-target filter, free-ball wait; levels 1, 2 and 3 cleared to VICTORY + Cross NEXT, level 4 board ready

**Reference sweep.** `python3 tools/ref_search.py 'super guide dots top bar aim limit' 'aim stagger stability scripted pad controller' 'peggle tutorial level script'`:

| Pattern | Hits | NOT COVERED by |
| --- | --- | --- |
| `super guide dots top bar aim limit` | none | all 21 checkouts |
| `aim stagger stability scripted pad controller` | none | all 21 checkouts |
| `peggle tutorial level script` | none | all 21 checkouts |

The fixes are local implementations in `scripts/play_tutorial.py`; no upstream code was copied.

**Blocker table (pz).**

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Top-row pegs above the rails never hit (level 2 in (py); level 4 in (pz)) | The blue/cyan guide dots vanish over the bright sky and top bar; only the magenta first 6-8 dots (13-16 px squares) remain. The old `y<110` cut and 18x18 dot filter dropped them. | pink dot detector + quadratic extrapolation | fixed | `pink_dots`/`pink_reading` (`scripts/play_tutorial.py:292`, `:332`); `pz_final_controller.log`: level 2 shot 2 target `(1644,128)` at err 1.7 px, level 2 cleared in 4 shots; 57 `why=clear/pink` readings; frames `out/frames/pz_final/flip-7224.png`.. |
| Quadratic aim error swung +-40 px at a fixed aim | RANSAC over triples in `_fit_quad` picked different 3-dot parabolas per frame on 4-8 dots; short arcs cannot pin curvature. | trimmed least squares + fixed-curvature ballistic fit | fixed | `_fit_quad` (`:147`), `_fit_kquad` (`:172`), `GUIDE_K=0.0017` (`:54`) measured 0.0015-0.0021 from free fits; `pz_final_controller.log` flip 1974..2004 (old code) vs level 3 errors -1.0..+2.7 px |
| Shot fired while the aim still coasted after a hold (missed `(644,186)`) | `abs(ex)<=3` fired on the first frame after a 350 ms hold; aim carried 40 px on to `(598,95)` by `flip-7794.png` | stability / fine-hold rule | fixed | `stable`/`close_ok` (`scripts/play_tutorial.py:1147-1149`); `pz_final`: 25 aimed shots, no coast miss; level 1 6 shots, level 2 4 shots, level 3 14 shots |
| Wasted shots at pegs the guide cannot reach | `choose_target` scored blocked pegs by a straight line only; the guide's far dot ends at its first collision | far-dot projection test | fixed | `guide ends NNpx before (x,y) -> blocked, retarget` (`:1116-1120`) 109 times in `pz_final_controller.log`; `blk` penalty in `choose_target` (`:622`) |
| Sticky target kept a missed pegged selected | Sticky bonus +150 outweighed a 70 px-per-miss penalty | none | fixed | `choose_target` (`:622`): bonus 60 once missed |
| Balls-left free balls take ~10 s each (98 s on level 2) | After 0 orange the aim phase waited for the guide, which is hidden until the stick moves, before pressing Cross | free-ball Cross without the guide | open | `pz_final_controller.log` flip 5094 (0 orange) -> 6426 (VICTORY, 98 s), 12 `no orange pegs -> Cross` lines; an untested fast-Cross edit was reverted from this pass |
| Level 4 not cleared inside 1200 s | Levels 1-3 took 1032.8 s (L1 267.5 s, L2 508.6 s, L3 1029.8 s); L4 board ready at flip 13308 with 167 s left; one shot fired | faster per-shot aim (90 ms hold ~17-20 px at the top; 12 aim caps), free-ball fix | open | `pz_final_controller.log`: `flip 13308: tutorial board ready pegs=11/44`, `flip 13848: FIRE shot 1`, timeout at flip 15,384 |

## (qa) — 2026-12-18 — scripted-pad controller: free-ball Cross timing, two-frame stable fire, one-frame hold spacing, tap holds, open-air pegs aimed direct; levels 1, 2 and 3 cleared to VICTORY + Cross NEXT, level 4 board ready + 2 shots

**Reference sweep.** `python3 tools/ref_search.py 'free ball balls left cross skip tutorial' 'stick hold duration pacing feedback guide latency' 'scripted controller aim hold limit oscillate'`:

| Pattern | Hits | NOT COVERED by |
| --- | --- | --- |
| `free ball balls left cross skip tutorial` | none | all 21 checkouts |
| `stick hold duration pacing feedback guide latency` | none | all 21 checkouts |
| `scripted controller aim hold limit oscillate` | none | all 21 checkouts |

The fixes are local implementations in `scripts/play_tutorial.py`; no upstream code was copied.

**Blocker table (qa).**

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Free-ball Cross pressed during the free ball's flight and skipped the VICTORY screen | The zero-orange aim branch pressed Cross every ~1.5 s regardless of the ball; `qa_try4` flips 8562-8718 crossed through BUCKET POINTS / TOTAL POINTS into the next level's loader (`flip-8724.png`) | cross-once-per-free-ball timing + score-plaque guard | fixed | aim-phase no-orange branch `scripts/play_tutorial.py:1030-1040`: >=3.0 s after zero orange, >=6.0 s since last action, no bottom buttons, `yellow_frac < 0.10`; `qa_final_controller.log` L2 5 Crosses (9162-9630) -> VICTORY 9690, L3 5 Crosses (12672-13062) -> VICTORY 13116; frames `out/frames/qa_final/flip-9342.png`, `flip-9546.png` show the tally before VICTORY |
| Shot fired one aim step wide after a fine hold | One captured frame after a 90 ms hold showed the first guest read only; the second read stepped the aim on to -10.3 deg before the ball left (fired err 3.2 px, ball 28 px right of (1028,412), `qa_try1/flip-5970.png`) | two-frame stable reading + one-frame hold spacing | fixed | `stable = two consecutive frames within 8 px` (`scripts/play_tutorial.py:1194`), `frame_iter - action_iter < 2` skip (`:1210`); `qa_final_controller.log`: 32 shots, fired errors 0.0-15.5 px, no double hold at the same error |
| 350 ms holds and an adaptive px rate thrashed the aim loop | A 350 ms hold moved 12-14 deg (200+ px overshoot); a measured px/ms rate from noisy 3-dot fits gave 222 ms holds that overshot to +-200 px; 303 holds on one shot (`qa_try3_controller.log` flip 3852..6354) | shorter hold cap, hold minimum tied to the flip period, adaptive rate reverted | fixed | `scripts/play_tutorial.py:804` (`hold_tap_ms = 0.65 * flip period`, 30-90 ms), `:1297` (hold cap 250 ms); `qa_final_controller.log`: 32 shots in 15,660 flips, no aim-loop thrash |
| Gap/blue ricochet fallback used on open-air pegs | `aim_point` sent every peg with y >= 350 to the gap shotgun after 2 misses; open-air pegs (1028,412), (1620,404) were never reached by 5 gap shots (`qa_try1` flip 6426, 10062) | y threshold for pocket pegs | fixed | `scripts/play_tutorial.py:594`: fallback only for y >= 500 (under the rails); `qa_final_controller.log` open-air pegs are aimed direct |
| Level 4 not cleared inside 1200 s | L1 11 shots / 410.0 s, L2 11 shots / 741.2 s, L3 8 shots / 1007.4 s; L4 board ready at flip 13224 (1013.5 s) with 2 shots fired before the timeout at flip 15,660 | faster per-shot aim: 10-15 holds per shot, each hold costs two captured frames (~0.8 s) | open | `qa_final_controller.log`: `flip 13224: tutorial board ready`, `flip 13578: FIRE shot 1`, `flip 14010: FIRE shot 2`, timeout at flip 15,660 |


## (qb) — 2026-12-18 — scripted-pad controller: ballistic-angle aim, fast components, near-vertical guide detection, tutorial hint card; levels 1 and 2 cleared to VICTORY + Cross NEXT faster, level 3 stalled on the beam guide and lesson cards

**Reference sweep.** `python3 tools/ref_search.py 'tutorial hint card small steps precision beam guide' 'ballistic guide angle launch tangent aim' 'guide dots ribbon beam continuous'`:

| Pattern | Hits | NOT COVERED by |
| --- | --- | --- |
| `tutorial hint card small steps precision beam guide` | none | all 21 checkouts |
| `ballistic guide angle launch tangent aim` | none | all 21 checkouts |
| `guide dots ribbon beam continuous` | none | all 21 checkouts |

The fixes are local implementations in `scripts/play_tutorial.py`; no upstream code was copied.

**Blocker table (qb).**

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Level 3 stalls after the first ball drops in the bucket | The level-3 tutorial draws the SUPER GUIDE as a continuous white/pink ribbon (flip-9480: one 572x108 px blob, no dot component) and then a rainbow beam (flip-13884); `guide_line` only finds 15-30 px dots, so the flight loop nudged from flip 8094 to the timeout (`qb_final_controller.log`) | a ribbon/beam guide reader (fit the continuous curve to the ballistic family) | open | `qb_final_controller.log` flip 8094..15972; frames `out/frames/qb_final/flip-9480.png`, `flip-13884.png` |
| Level-3 lesson cards not dismissed by Cross | The cards wait for their own input ("TAP LEFT BUTTON, RIGHT BUTTON, L1 OR R1 TO AIM IN SMALL STEPS", "HOLD L2 OR R2 WHILE AIMING FOR BETTER PRECISION"); a bare Cross left the card up for 20+ s (flip 11088..13248) | lesson demo inputs before Cross | implemented, not guest-verified | live test on the same run: R1 + d-pad right + Cross dismissed card 1; L2/R2 held with the stick + Cross dismissed card 2; handler `scripts/play_tutorial.py:1128` |
| Tutorial hint card dims the board and reads as pegs 0/0 | The card covers the board with a dark overlay; the (qa) level-4 stall (`qa_final_controller.log` flip 14106..15660) is this card, not a game-side blocker | card detector + demo inputs + Cross | implemented, guest-verified detection | `hint_overlay` `scripts/play_tutorial.py:670`; `qb_final_controller.log` flip 11088 `tutorial hint card (flight)`; `qa_final` frames 14106..15606 all match the detector |
| Per-shot aim time (10-15 holds per shot) | Each hold cost two captured frames and the px probe moved 2-4 deg per hold | ballistic-angle hold length + fast components | fixed | `qb_final`: L1 9 shots / 267.6 s (qa 11 / 410.0 s), L2 9 shots / 583.0 s (qa 11 / 741.2 s); aim median 6.4 s |
| Near-vertical guide read as absent | Dots over the lower sky are (106,215,239), between the old blue and cyan gates; the dot box dropped h=17 dots; a 350 ms nudge then moved +33 deg | `m_cyan2`, dot box 140..560/15..30, chain grouping | fixed | `qb_t3` flip 2112/2142; `guide_line` `scripts/play_tutorial.py:262-307` |
| Level 4 and level 5 not reached | Level 3 not cleared (beam guide + lesson cards) | level-3 guide reader | open | `qb_final_controller.log`; Gate 3 NOT MET |

## (qc) — 2026-12-18 — scripted-pad controller: continuous beam guide reader (muzzle-origin fit), free-ball aim swing, px-path hold table, near-vertical fire rule, aim-travel preference, coast guard; levels 1-4 each VICTORY + Cross NEXT, level 5 board ready

**Reference sweep.** `python3 tools/ref_search.py 'super guide beam ribbon white core centerline' 'muzzle origin ballistic trajectory launch angle guide' 'free ball extra ball bucket aim avoid sweep'`:

| Pattern | Hits | NOT COVERED by |
| --- | --- | --- |
| `super guide beam ribbon white core centerline` | none | all 21 checkouts |
| `muzzle origin ballistic trajectory launch angle guide` | none | all 21 checkouts |
| `free ball extra ball bucket aim avoid sweep` | none | all 21 checkouts |

The fixes are local implementations in `scripts/play_tutorial.py`; no upstream code was copied.

**Blocker table (qc).**

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Level-3 SUPER GUIDE beam not read | The level-3 guide is a continuous beam (qb_final flip-9480 white core (255,255,255); flip-13884 rainbow beam; flip-8400 pink; flip-10350 yellow core (255,255,246)) and `guide_line` only accepted 15-30 px dots | row-following beam centreline + muzzle-origin ballistic fit | implemented, integration-tested on guest frames, not guest-verified | `beam_guide` `:243`, `beam_alpha` `:512`, `needed_alpha_beam` `:540`, wired `:391/:409/:413/:1523`; fits on qb_final frames rms 0.36-2.94 px, far-point delta within +-2 deg; no beam frame in qc_final |
| Free-ball Cross loop with no VICTORY | Each free ball fired at the unchanged aim; the ball fell in the EXTRA BALL bucket every time (try1 flip 8808..8826: BALLTECTOR 6 -> 5 -> 6 in one Cross, pegs unchanged; 30+ Crosses to timeout) | aim swing before each free-ball Cross | fixed (guest-verified) | `:1388`, `:1090`; qc_final L1-L4 free balls 1/3/17/10, one Cross per ball, VICTORY held |
| px-path holds too short | 282 of 582 holds in try2 had no angle delta (target outside the pivot-origin family) and used 2.2 ms/px capped at 250 ms: a 467 px error moved 2-9 deg per hold (flip 9222..9354) | measured hold table with |ex|/8 deg and 300 ms cap | fixed (guest-verified) | `:1771`; qc_final 216 holds for 30 shots (7.2 per shot, try2 18.5) |
| Near-vertical aim hit the 16-hold cap | Short dot chain's y(x) quadratic extrapolates badly: try2 flip 9000..9102 read delta -0.1..-1.4 deg with ex 20-107 px | trust the family delta when |gdeg| < 25 deg | fixed (guest-verified) | `:1628`; qc_final 1 aim cap (L3 flip 8250, err -3.3 px) |
| Aim oscillation on the last orange peg | Holds issued while the aim still coasts stack the previous tail (try2 flip 8652..8658: 110 ms hold after 300 ms moved 11.5 deg; limit cycle flip 8004..8814, 3 aim caps, 3 misses) | coast guard: wait for a still reading within 1.2 s after a hold | fixed (guest-verified) | `:1713`, `:1787`; qc_final L1-L4 cleared, 1 aim cap in 30 shots |
| Free-ball phase is the largest time sink | The +-250 ms swing still returns balls to the EXTRA BALL bucket (L3 17 balls, 161.1 s; L4 10 balls, 97.0 s after the last orange peg) | aim the free ball away from the bucket in one hold | open | qc_final controller log flip 8448..10278 and 12606..13650 |
| Level-3 lesson cards not dismissed by the controller | Cards wait for their own input (demo inputs in the (qb) handler `:1128`); the card did not appear in qc_final (0 hint cards: no aimed shot dropped in the level-3 bucket) | exercise the handler in a run with a bucket ball | implemented, not guest-verified | handler `:1128`; manual test in qb_final flip 13200/13700 |
| Level 5 not cleared | Board ready at 1030.7 s, 5 shots to the 1200 s timeout (pegs 2/19) | free-ball and per-shot aim time | open | qc_final controller log flip 13812..16062; Gate 3 NOT MET |

## (qd) — 2026-12-18 — scripted-pad controller: banner-based VICTORY/TRY AGAIN test, orange-brick pegs, free-ball aim-away, coast wait only after long holds, board-independent beam reader; levels 1-2 VICTORY + Cross NEXT, both lesson cards dismissed, level 3 beam stall root-caused and fixed after the run

**Reference sweep.** `python3 tools/ref_search.py 'brick shaped pegs orange rectangle clear all pegs' 'victory try again result screen banner' 'scripted controller aim hold coast settle long hold'`:

| Pattern | Hits | NOT COVERED by |
| --- | --- | --- |
| `brick shaped pegs orange rectangle clear all pegs` | none | all 21 checkouts |
| `victory try again result screen banner` | none | all 21 checkouts |
| `scripted controller aim hold coast settle long hold` | none | all 21 checkouts |

The fixes are local implementations in `scripts/play_tutorial.py`; no upstream code was copied.

**Blocker table (qd).**

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| TRY AGAIN result screens were read as VICTORY | The old `victory_screen` used the progress checkmark, which stays on every result screen after level 1 (qc_final flip-5844/10392/13776 are TRY AGAIN) | banner test: VICTORY one word span 504, TRY AGAIN span 788 with letters below y 225 | fixed (guest-verified) | `victory_screen` `:925`; qd_final L1 3384 (`flip-3384.png` VICTORY 196,040) and L2 6564 (`flip-6564.png` VICTORY 136,190) read VICTORY and advanced with Cross NEXT; qd_final2 TRY AGAIN at 3096/11028/16092 retried |
| Orange bricks not counted as pegs (level 2 unkillable) | The "Behold: Bricks!" orange targets are 255,131,31 rectangles, not circular pegs (qc left 2 bricks at (559,300) and (1574,368)) | `brick_pegs` mask + `bricks_now` in `choose_target`/`aim_point` | fixed (guest-verified) | `:999`, `:1010`; qd_final L2 14 bricks at ready, brick targets logged (flip 5592), cleared in 9 shots |
| Free-ball phase looped into the EXTRA BALL bucket | A free ball fired at the unchanged aim; the bucket returned it (qc/try1) | `bucket_center` + free-ball aim 78 deg away from the bucket, one Cross | fixed (guest-verified) | `:1090`, `:1490`; qd_final L2 free ball at 6486 `x=1114 + Cross pegs=0/10`, VICTORY at 6582; qd_final2 no free ball |
| Aim time 21-36 s per shot | The coast guard waited 1.2 s for a still reading after every hold, and 250 ms holds got only 250 ms worth of step | coast wait only after holds >= 250 ms; 400 ms holds for |delta| > 24 deg; moved-and-still reading accepted after 1 frame | fixed (guest-verified) | `:1957`, `:1901`, `:1707`; qd_final 22 shots, 223 holds, aim median 12.7 s (L1 12.3, L2 10.9, L3 21.5 s), 0 aim caps; `stable` rule unchanged `:1725` |
| Level-3 SUPER GUIDE beam not read | `beam_guide` required the beam start at x 1230 +- 70 (muzzle x at y 220 is 990..1502 with the aim); the chain that merged the bounce arc or the ball trail failed the fit; `beam_alpha` searched both sides of the pivot (qd_final2 flip 13038 fit +66.7 for a -63.6 beam) | multi-start line-top chain selection, prefix trim by family rms, >= 60 points / >= 70 rows, side-gated `beam_alpha`, no blocked retarget on beam | implemented, integration-tested on guest frames, not guest-verified | `beam_guide` `:243`, `beam_alpha` `:600`, `:1746`; qd_final 13 frames -14.7..-39.2/52.8/78.4 deg rms 1.14..2.04; qb_final 7 frames 36.3..61.2 rms 0.37..2.33; qd_final2 11778 50.3 rms 0.71; 18-pt stub and non-beam frames None; qd_final read `path=beam` only from flip 15462 (d +46.8 -> +9.3 at 16194, no beam shot before the timeout); qd_final2 (before the side/60-point gates) fired 5 shots on `path=beam` (11778..14988, d -0.1..+1.1 deg) |
| Level-3 lesson cards not dismissed by the controller | Cards wait for their own input (demo inputs in the hint handler) | `hint_overlay` demo inputs; AIM overlay left+Cross | fixed (guest-verified) | `:1187`; qd_final card 1 at 8286 (`flip-8286.png`, flight demo + Cross OK), card 2 at 8454 (`flip-8454.png`, aim left+Cross), board ready 8304/8472; qd_final2 11952/12096 |
| Field-board aim (level 1, 25 orange pegs) fails | Short guide chains (3-8 dots) on the upper rows: the px quadratic extrapolates badly and the family alpha is 15-25 deg off the chord (qd_final2 flip 4524 guide=53.8 a=76.6), so 250/300 ms holds oscillate (9-15 attempts, err -24..+17 px) | trust the family delta only on chains >= 8 dots with rms <= 1 px; hold by the target angle from the guide chord otherwise | open | qd_final2: level 1 attempted 3 times (7/17/9 shots), TRY AGAIN at 229.6/809.8/1192.3 s |
| Level 3-5 not cleared | qd_final: level 3 stalled on the beam from 9912, shot 6 at 9726, timeout at 16260; level 4-5 not reached | beam reader (fixed, not yet run) and aim quality | open | qd_final controller log flip 6678..16260; Gate 3 NOT MET |

## (qe) — 2026-12-18 — scripted-pad controller: muzzle-origin ballistic family for dot guides (aim-model bias), result-banner verdict stabilisation; levels 1-2 VICTORY + Cross NEXT (10/10 shots), beam-path shots and both lesson cards on level 3

**Reference sweep.** `python3 tools/ref_search.py 'scripted controller aim attempts cap hold pacing table' 'free ball launch cross skip wait ball in flight' 'capture frames every N flips flip counter'`:

| Pattern | Hits | NOT COVERED by |
| --- | --- | --- |
| `scripted controller aim attempts cap hold pacing table` | none | all 21 checkouts |
| `free ball launch cross skip wait ball in flight` | none | all 21 checkouts |
| `capture frames every N flips flip counter` | none | all 21 checkouts |

The fixes are local implementations in `scripts/play_tutorial.py`; no upstream code was copied.

**Blocker table (qe).**

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Last orange peg missed on the field board (level 1 TRY AGAIN at 730.3 s) | The aim loop used the pivot-origin family `guide_alpha`/`needed_alpha` for dot chains, but the ball leaves the muzzle tip BEAM_R = 100 px away; on steep short arcs the pivot fit is biased 2-6 deg (qe_final flip-4688: pivot -23.2 deg rms 1.14, muzzle -21.0 deg rms 1.27, chord -16.7; peg (984,620) needs -16.4 muzzle vs -17.9 pivot; shot 9 went 4.6 deg left) | muzzle-origin fit for all guides (`beam_alpha` with first-arc trim, `needed_alpha_beam`) | fixed (guest-verified) | `:1702-1722`, `:586`, `:600`; qe2_final L1 10 shots + VICTORY at 365.1 s, L2 10 shots + VICTORY at 690.9 s (qe_final: 16 shots + TRY AGAIN, 1017.6 s) |
| Result banner fade misread | `victory_screen` reads a fading banner wrongly (qd_final 3366 TRY AGAIN fade read as VICTORY, qd_final2 11046, qe_final 11800 VICTORY fade read as TRY AGAIN) | press only after the verdict is unchanged for 0.6 s (`result_win_since`) | fixed (guest-verified) | `:1398`, `:1411-1418`; qe2_final 4116 TRY AGAIN fade -> 4136 VICTORY -> 4144 dismissed; 7552 -> 7572 -> 7580 |
| Beam guide never fired on | (qd) fixed the beam reader (multi-start, side gate, 60-point gate) but no run fired on it | - | fixed (guest-verified) | qe2_final level 3 shots 2 and 3 on `path=beam` (flips 8600, 9380, 11 beam lines); qe_final 12524, 13100 |
| Level 3-5 not cleared | qe2_final level 3: 10 shots, 1 orange / 14 blue left at the timeout (13496 flips); 149 `guide absent -> nudge`, 9 aim caps | beam/hint handling on the pipes board, aim time | open | qe2_final controller log flip 7644..13496; Gate 3 NOT MET |
| Aim time still 0.4-107 s per shot | long `guide absent` stretches and 16-hold caps | faster guide acquisition | open | qe2_final 30 shots, 467 holds, median 18.9 s |

## (qf) — 2026-12-18 — scripted-pad controller: small-dot SUPER GUIDE reading, inlier-trimmed muzzle family fit, blocked-retarget gate, double-hold guard; levels 1-2 VICTORY + Cross NEXT, level 3 still short (2 orange pegs left at the 1200 s timeout)

**Reference sweep.** `python3 tools/ref_search.py 'guide dot size small dots pipes board super guide beam' 'hold duration aim response degrees per hold table' 'blocked retarget guide ends far dot peg collision' 'inlier robust fit residual guide chain'` (`work/logs/qf_ref_search.txt`):

| Pattern | Hits | NOT COVERED by |
| --- | --- | --- |
| `guide dot size small dots pipes board super guide beam` | none | all 21 checkouts |
| `hold duration aim response degrees per hold table` | none | all 21 checkouts |
| `blocked retarget guide ends far dot peg collision` | none | all 21 checkouts |
| `inlier robust fit residual guide chain` | none | all 21 checkouts |

The fixes are local implementations in `scripts/play_tutorial.py`; no upstream code was copied.

**Blocker table (qf).**

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Pipes-board SUPER GUIDE read as 4-16 dots only | The guide dots on level 3 are 10-15 px squares (n 63..111) that the 15..30 px / n>=140 box dropped; the chain ended 100-400 px short and every far dot failed the blocked test | small-dot box `40<=n<140, 6<=w<=20, 6<=h<=20, r>=140 px` from the pivot; chain gate 3 non-small or 5 dots; beam preferred for chains < 5 | fixed, guest-verified on guide reading | `guide_line` `:417`, `:470`, `:503`, `:508`; qf2_final `guide absent` 149 -> 115, `blocked, retarget` 45 -> 30; 0 lost alphas / 0 diffs > 1 deg on frame samples |
| "blocked, retarget" fired on truncated chains | The far dot of a short chain was 30-287 px from any peg yet the test retargeted after 3 blocked frames | `guide_end_collision(far, pegs)`: far dot within 40 px of a peg or below y 150 | fixed, guest-verified | `:401`, `:1803`; qf2_final 30 retargets (qe2_final 45 on L3 alone) |
| Muzzle family fit pulled by one stray dot | Least squares over the whole chain let one background bit move alpha by several degrees | inlier trim: `|res|<=6`, >= 3 inliers, inliers*5 >= 2*len, rms <= 4.0 px | fixed, unit-checked against f9f6539 | `beam_alpha` `:623`; 0 diffs > 1 deg on qd_final2/qe_final samples and 59 L3 frames |
| Duplicate hold before the first is visible | A hold shows in the reading 1-2 captured frames later; a second hold went out before it appeared | no second hold while `waited < 3` and the aim has not moved | fixed | `:1898` |
| Aim caps 9 -> 14; L3 ends with 2 orange pegs left at 1200 s | The pad is polled at 2-4 flips: each 190-300 ms hold steps the aim 8.5-12.6 deg, so a target angle between lattice points (e.g. need -56.3, aim -51.7 or -64.7) is unreachable in the 2.2 deg fire window; the capped shot misses by 11-17 px | partial stick deflection (lx 128..230) or a release shorter than one poll | open | qf2_final 12004-12024, 10828, 11656, 13508; aim caps L3 6 -> 9 |
| Shorter hold table regressed level 1 | 70/100/120/180/250 ms table with double-hold wait: L1 3 aim caps, TRY AGAIN at 302.0 s | reverted to 70/110/190/250/300/400 ms | reverted | qf_final trial (aborted at flip 6332), `:2028` |
| Level 3-5 not cleared | qf2_final: L1 358.7 s (with retry), L2 685.5 s, L3 11 shots, timeout with 2 orange / 6 pegs left; level 4-5 not entered | aim lattice and aim time | open | qf2_final controller log flip 7664..13624; Gate 3 NOT MET |

## (qg) — 2026-12-18 — scripted-pad controller: fine aim with the game's small-step buttons (D-pad / L1 / R1 holds) for angles under 6 deg, small-dot guide box reverted on the (qf) A/B pair, aim-lattice probe runs; level 1 VICTORY in 6 shots / 254.5 s and 0 aim caps in the stopped run

**Reference sweep.** `python3 tools/ref_search.py 'd-pad small step aim button gamepad fine aim precision' 'partial stick deflection dead zone analog' 'aim lattice poll quantization step'` (`work/logs/qg_ref_search.txt`):

| Pattern | Hits | NOT COVERED by |
| --- | --- | --- |
| `d-pad small step aim button gamepad fine aim precision` | none | all 21 checkouts |
| `partial stick deflection dead zone analog` | none | all 21 checkouts |
| `aim lattice poll quantization step` | none | all 21 checkouts |

The fixes are local implementations in `scripts/play_tutorial.py`; no upstream code was copied.

**Blocker table (qg).**

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| Aim lattice: stick holds step 0.4-12.6 deg at random | Pad poll phase and machine load change the angle a hold moves (190 ms: 2.7-4.6 deg from rest unloaded, 0.4-0.9 loaded, 12.6 stacked); partial stick deflection is dead (lx 200/160/96/56 for 150 ms: 0.0 deg) | the game's small-step buttons: D-pad right 0x20 / left 0x80 (L1 0x400 / R1 0x800), 0.15-0.3 deg per 70 ms tap, 0.8-1.05 deg per 600 ms hold, about 1.6 deg/s under load and from rest | fixed, guest-verified on levels 1-2 (stopped run) | `FINE_DEG_S`/`FINE_MAX_DEG` `:62-63`, fine branch `:2106-2160`; probes `qg_probe2`/`qg_probe3`; `qg_final` 24 `hold fine`, 0 aim caps, L1 6 shots / 254.5 s |
| Small-dot guide box (qf) suspect for extra aim caps | The (qf) small-dot box added guide reads on level 3 but changed no family alpha where both variants read; A/B pair: qe2_final (no box) 9 aim caps, L3 1 orange left / 10 shots; qf2_final (box) 14 aim caps, L3 2 orange left / 11 shots | revert to the 15..30 px / n>=140 box; keep inlier trim, blocked gate, double-hold guard, beam preference | reverted | `guide_line` `:493-507`; frame samples 0 diff > 1 deg, 0 lost |
| Probe mode for the aim response | No way to hold the aim still and send one input at a time | `PLAY_PROBE=1/2` plan (`:65-107`): centre the aim (|alpha| <= 30), one input per step, print alpha and chord | fixed (measurement only) | `qg_probe2`, `qg_probe3` controller logs |
| Fine hold clamp on the px path is long | The px path (delta None) enters the fine branch at |ex| <= 48 px and the clamp allows a 3000 ms D-pad hold (`qg_final` 1004: 47.4 px -> 3000 ms) | shorter clamp or family path only | open | `qg_final` controller log flip 1004 |
| Level 3-5 not cleared | qg_final was stopped by the user at flip 3676 (about 300 s) during level 2 shot 4 (4 orange / 18 pegs left); level 3 not reached | full 1200 s run of this tree | open | `qg_final` controller log; Gate 3 NOT MET |

## (qh) — 2026-12-18 — player window mode (`--play`, SDL3 window + Vulkan swapchain direct present of the translated flip target) and draw-cost split into BC3 hash/bind/target with hash counters; 60 s `--play` profile and a 1200 s tutorial run (boards 1-4 VICTORY, pipes board not cleared, 11.4 flips/s)

**Reference sweep.** `python3 tools/ref_search.py 'draw cost profiling texture hash cache BC3 content hash' 'SDL window vulkan surface swapchain present target' 'windowed player mode present translated target'` (`work/logs/qh_ref_search.txt`):

| Pattern | Hits | NOT COVERED by |
| --- | --- | --- |
| `draw cost profiling texture hash cache BC3 content hash` | none | all 21 checkouts |
| `SDL window vulkan surface swapchain present target` | none | all 21 checkouts |
| `windowed player mode present translated target` | none | all 21 checkouts |

The changes are local implementations in `gpu/` and `src/`; no upstream code was copied.

**Blocker table (qh).**

| Blocker | Root Cause | Dependencies | Status | Verification |
| --- | --- | --- | --- | --- |
| BC3 content hashing dominates texture time | Same atlas re-hashed across different T# descriptors in one epoch; `validated_epoch` cache is per slot, not shared by source surface | shared per-source-surface hash cache for an epoch | open | `gpu/command_processor.cpp:1419-1496`; `play_gpu_cost2.log` 112,500 draws: hash 3,804.5 ms in 3,193 calls / 43.9 GB of 4,426.3 ms texture |
| Software GCN decode/translation dominates submit | `[gnm-cost]` gpu backend 5,385.9 ms over 2,000 buffers vs resolve 1.7 ms and software decode 31.2 ms; ~280-400 draws/flip | profile `gnm_decode_stream`/`xform_draw`, cache per-draw translation | open | `play_gpu_cost2.log`; `[cost]` flips show ~32 ms intervals, 17-23 ms HLE submit (retire) |
| Player-window resize lifecycle | `p2gpu.cpp` recreates swapchain views on resize; `renderer`'s `config_.swapchain_extent` is not updated | pass extent/swapchain recreation to Renderer | open | `gpu/p2gpu.cpp`; not exercised beyond window-close |
| Interactive input and Escape path in `--play` untested | Scripted-pad runs are headless; only `[play] window close requested, exiting` (exit 0) was observed | verify keyboard/gamepad input and Escape; centralise SDL event pumping or lock between `libScePad` reader thread and render loop | open | `work/logs/play_gpu_cost2.log` tail |
| Pipes board (level 3) not cleared | `qh_final` 9 shots to TRY AGAIN at flip 12732, retried, 1 shot at flip 13492 before the 1200 s timeout; 7 aim caps total | aim time and lattice/cap handling on the pipes board | open | `qh_final_controller.log`; Gate 3 NOT MET |
