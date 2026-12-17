# Roadmap

Phases are sequential. Each one has an exit criterion that can be checked, not
a feeling: a phase that "mostly works" is not finished, because the next phase
builds on it. The measured history of every attempt is in
[BOOTLOG.md](BOOTLOG.md); this file keeps the phase states, the criteria and
the current position.

State legend: **done**, **in progress**, **queued**.

## Current state

- Current stop (pu): **Gate 3 is NOT MET; the scripted-pad controller clears tutorial level 1 to VICTORY again and plays the second tutorial level, clearing 3 of its 5 orange pegs.** `scripts/play_tutorial.py` fixes the guide-dot fallback (level-2 HUD specks formed a false guide line during flight), removes the wheel exclusion that cut the guide line at steep angles, replaces the fixed hex-grid peg sampler with a colour/shape component detector plus temporal tracking and a sticky target, and adds a wall-bank aim fallback after two direct misses. `work/logs/pu2.log` + `work/logs/pu2_controller.log`, frames `out/frames/pu_final` (768 PNGs): fresh boot -> tutorial level 1 cleared in 8 shots -> VICTORY at flips 4488-4512 -> Cross NEXT at 704.6 s -> level 2 loaded at flip 4536 -> 5 orange pegs detected, shot 1 clears 3 -> the two remaining pegs at (710, 570) and (1512, 568) sit behind the rails and shots 2-8 (direct and bank) miss; stopped by hand at flip 9024 (995.7 s guest time, 1,505 flips, 9.1 flips/s average), 0 refused/SMRD/PS/draw/V#/resource errors. Frame comparison `python3 tools/frame_compare.py out/frames/pu_final --against out/frames/reference`: port 768 frames 691 coloured median 7,496 colours 100.0 % lit vs reference 240 frames 233 coloured median 1,362 colours 100.0 % lit, colour ratio 0.182. Open: the two rail-blocked level-2 pegs, host cost, GCN/tiling/format gaps, PSN, NpMatching2. Next measurement: Make the controller clear the two rail-blocked orange pegs on the second tutorial level (bank shots or a reachable angle) and measure the level-2 VICTORY/results screen and gameplay cadence.
- Previous stop (pt): **Gate 3 is NOT MET; the scripted-pad controller plays the tutorial from boot to board clear, VICTORY and the next-level transition, with the guest-pointer guard-page check and live input compaction fixed.** `scripts/play_tutorial.py` (repository controller) aims from the SUPER GUIDE dot line at full stick deflection (~39.4 deg/s), fires only after one stationary frame, penalizes missed targets, handles menus, prompts and the VICTORY/TRY AGAIN screens, and never holds a menu Cross into gameplay. `work/logs/pt_final.log` + `work/logs/pt_final_controller.log`, frames `out/frames/pt_final` (911 PNGs): fresh boot -> tutorial board (25 orange pegs, BALLJECTOR 10) -> 10 aimed shots (per-shot score 0 -> 70,220, BALLJECTOR 10 -> 3, orange pegs 24 -> 2; shots 4 and 7 miss their targets) -> shot 10 clears the last 2 orange pegs -> celebration `TOTAL POINTS 182,310` -> VICTORY `FINAL SCORE 186,520` with the green `CLEAR ALL PEGS` checkmark (flips 3810-3828) -> controller Cross NEXT at flip 3822 (pad HLE `buttons 0x4000` at 383004 ms) -> next-level board loaded (flips 3834/3840, BALLJECTOR 10) and the controller fires shot 1 on it at flip 4044. `src/runtime/modules.c:133-178` `p2_hle_guest_pointer` checks every page with `process_vm_readv` (PROT_NONE guard pages rejected; `tests/test_dispatch.c:227-270`); `src/runtime/modules.h:516` `P2_INPUT_MAX_STEPS` 512 and `src/runtime/modules/p2input.c:83-112,217-218` `input_compact()` keep the live stream alive past 128 steps (`tests/test_input_script.c:311-346`). Build warning-clean, ctest 46/46. Frame comparison `python3 tools/frame_compare.py out/frames/pt_final --against out/frames/reference`: port 911 frames 822 coloured median 7,547 colours 100.0 % lit vs reference 240 frames 233 coloured median 1,362 colours 100.0 % lit, colour ratio 0.180. Open: the next tutorial level, 1:1 physics/rendering/audio match, host cost, GCN/tiling/format gaps, PSN, NpMatching2. Next measurement: Play the next tutorial level to its clear/results screen with scripts/play_tutorial.py and measure the tutorial/gameplay host cadence and remaining GCN/tiling/format gaps.
- Previous stop (ps): **Gate 3 is NOT MET; the GPU base-vertex vertex-stream prefix copy and per-slot buffer leak are fixed, and the tutorial shot lifecycle is guest-verified.** `computeSequentialVertexWindow` (`gpu/command_processor.hpp:22-27`, `gpu/command_processor.cpp:30-44,810-825`) copies only `index_count` records at `first_vertex * stride` and synthesizes indices `0..index_count-1`; `gpu/renderer.cpp:1496-1505,1518-1523` destroys the old per-slot vertex/index buffer before replacing it. `tests/test_vertex_window.cpp` (ctest `vertex_window`) pins the slice; build warning-clean, ctest 45/45 before commit (46/46 after). `work/logs/ps_diag3.log` measured the failure (`buffers=11621 memory=4.77 GB`, `radv/amdgpu: Not enough memory for command submission` on `streams=3/798592/798592/798592`); `work/logs/ps_final.log` (timeout 160 s, exit 0) decodes 944,181 draws with 0 submit failures. Aim limits: `work/logs/ps_aimlim.log` clamps at `(-0.9735,-0.2285)` / `(+0.9735,-0.2285)` (±103.21° from straight down, 13.21° above horizontal); frames `out/frames/ps_final/flip-2168.png` and `flip-2256.png` show the SUPER GUIDE at both limits. Three scripted shots: BALLJECTOR 10 -> 9 -> 8 -> 7, score 0 -> 6,940 -> 7,060 -> 7,100, with pegs removed and hit popups. Open: clear the tutorial board to the results/next level, host cost, GCN/tiling/format gaps, PSN, NpMatching2. Next measurement: Clear the tutorial's remaining orange pegs with further scripted shots and measure the results/next-level transition and gameplay cadence.
- Previous stop (pr): **Gate 3 is NOT MET; the HLE libc `_FSin`/`_Sin` quadrant selector is fixed and the launcher now moves.** `h_sin_fp` and `h_fsin_fp` (`src/runtime/modules/libc.c:2633-2669`) return cosine for any nonzero quadrant in `rdi`; the Gun's aim update (`0x402dd6e2-0x402dd703`) calls `_FSin(angle, 0)`/`_FSin(angle, 1)` for its rotation matrix and the aim vector at `Gun+0x448/+0x44c` now rotates instead of collapsing (`work/logs/pr_trace3.log` vs `pr_trace4.log` at `0x4018de30`). `tests/test_libc_exports.c:85-117` pins both selectors; build warning-clean, ctest 45/45. `work/logs/pr_aim3.log` reaches gameplay (BALLJECTOR 9, MULTIPLIER x1, score 6,400); scripted lstick `(0,128)` at 102108 ms rotates the launcher and `out/frames/pr_aim3/flip-2050.png` shows the aim line down-left. Open: clear the tutorial board to the results/next level, second shot, host cost, GCN/tiling/format gaps, PSN, NpMatching2. Next measurement: Run a clean idle-host scripted tutorial playthrough with the aim fix to clear all orange pegs, measure the results/next-level transition and gameplay cadence, and confirm the launcher's left/right limits.
- Previous stop (pq): **Gate 3 is NOT MET; the per-thread range-step fix resolves exit-133 at 0x479875; MainWidget input consumer traced; tutorial aim still blocked at unnamed downstream object.** `src/boot/boot.c:2680-2720` makes the page write-watch single-step state `__thread` with `p2_range_page_step_set`/`p2_range_page_step_take`; `tests/test_watch_step.c` (ctest `watch_step`) proves two threads single-stepping through the same page no longer fault (exit-133 in `work/logs/pp_final.log` fixed). Breakpoints at `0x405d8867` (cap 2, stack 12) in `work/logs/pq_brk_consumer.log` hit for lstick axis 0 and 1: `rdi` vtable `0x40c2ffb8` (`10MainWidget`), `rax=0x40302800`; chain: observer (`GameApp` `0x40c1ebb0`) `+0x378` -> `0x404b7020` -> `0x405d8830` (loads `app+0x100`, tail-jumps vtable `+0x260`) -> `0x40302800` builds event record (type `0xe`, axis id, normalized value) and dispatches via `[MainWidget+0x178]->vtable[+0x28]`. Gate `*(u8*)(*(ptr*)0x40ca8330 + 0x69e)` is true (`[frontmgr]` logs: `+0x69e=1`). The downstream object at `MainWidget+0x178` and its slot `+0x28` are not yet named; live controller `/tmp/pq_play.py` tested both sticks and D-pad; launcher stays pinned at down-right limit (`work/logs/pq_play.log:1466-1740`, `ball=(1276,225)` constant). Build warning-clean, ctest 45/45. Open: name the aim consumer at `MainWidget+0x178`, fix owning layer (controller design/input delivery/game script/pad HLE), clean idle-host tutorial playthrough.
- Current stop (pp): **Gate 3 is NOT MET; the tutorial-to-gameplay transition is input-driven and the scripted-input timeline now carries a full level.** `p2_input_parse` (`src/runtime/modules/p2input.c:23-70`) caps at `P2_INPUT_MAX_STEPS` 128 instead of 32 (`src/runtime/modules.h:516-527`), per-step `seen` replaces the 32-bit mask, and `p2_input_time_axes` (`p2input.c:103-122`) keeps the previous stick axes on button/release steps (`has_axes`). `tests/test_input_script.c:72-94,123-138` pins the 40-step/128-step cap and axis persistence; build warning-clean, ctest 44/44. Fresh run `work/logs/pp_test.log` (host loaded: Path of Exile 2 at ~500 % CPU, load 20-24; menu script scaled 2x) exits 0: 1,637 flips, 295,506 draws, 0 refused/V#/SMRD/PS/resource errors; gate `0x402f7408` reaches state 3 `SingleplayerModeState`; frames `out/frames/pp_test/flip-1260,1400,1500,1590..1630.png` show the title, tutorial dialogs, `HIT ALL ORANGE PEGS TO WIN!`, then live gameplay (`BALLJECTOR 9`, `MULTIPLIER x1`, pegs, ball in flight, hit popups) with capitals intact and 0 white/sparse frames after the fade. Open: clearing the tutorial board to the results/next level, remaining host cost, GCN/tiling/format gaps, real PSN catalog and NpMatching2 callbacks. Supersedes the (po) note on the tutorial stop.
- Current stop (po): **Gate 3 is NOT MET; the early startup SIGSEGV at guest 0x18317 is fixed at the network layer.** `src/runtime/modules/libnet.c` sets `SO_REUSEADDR`/`SO_REUSEPORT` on P2P sockets and handles `EADDRINUSE` on a datagram bind by sharing the port or taking an ephemeral host port, so PopNet's startup bind succeeds instead of deleting its wrapper without clearing global `0x40c53270`; `tests/test_libnet.c` pins both cases. Three clean 125 s runs (`work/logs/po_run1/2/4.log`) reach the tutorial at 5.04/5.12/5.45 flips/s with 0 refused/SMRD/PS/draw/V#/resource errors, state 3 via `0x402f7408` and intact capitals. Open: remaining tutorial host cost, GCN/tiling/format gaps, real PSN catalog, NpMatching2 callbacks, and the guest's latent delete-without-clear path if another startup failure sets `CPopNetCore+0xf8=1`. Supersedes the (ph) note about `0x18317`.
- Current stop (ph): **Gate 3 is NOT MET; the thread-local guest-call guard lets the tutorial qsort comparator run, and the clean tutorial run records 0 refused calls (was 8).** `t_guest_call_locked` (`src/boot/boot.c:1088`) is now `__thread`, so a GNM submission on one thread no longer refuses `p2_hle_call_guest()` on another; the same-thread guard is unchanged. Clean `work/logs/ph_final.log` exits 0: 1,449 flips presented (all translated target), 4,219 pad reads, scripted stick at 72/76 s, 16 frames in `out/frames/ph_final/`; a temporary probe (`work/logs/ph_trace.log`, print removed) recorded `[ph-qsort] comparator 0x407476d0 called`. One earlier attempt exited 139 with guest SIGSEGV at `0x18317` (not reproduced). Open: alternating pure-white/sparse tutorial frames (flips 1260-1420), tutorial phase at 2.87 flips/s (last 16 flips median 348.1 ms, longest submission 424.6 ms), intermittent 52 s stall, B63 leading cell, real PSN catalog. Build warning-clean; full ctest 43/43. Supersedes (pg) for the qsort refusal only; B77 remains open.
- Current stop (pg), partial pass: **Gate 3 is NOT MET; the tutorial white/black bands are fixed by the logical 1215x1080 colour-target extent, but alternating mostly-white/sparse frames and an intermittent 52 s stall remain open.** `parseCbExtentHint` (`gpu/command_processor.cpp/hpp`) decodes the `0xC0001000` NOP extent hint after the `CB_COLOR0_CMASK` write (`0x31F..0x322`); `CommandProcessorState::cb_extents` feeds `TranslatedDraw::target_width/height`, and `gpu/renderer.cpp` creates named targets at that extent and uses the target image extent for render area/scissor. Target `0x1f7568000` is 1215x1080 (CB pitch 1280/slice 1088 are padding); the old 1920x1080 target squeezed the scene and left bands. `Pm4Walker::next` also recovers an `ACQUIRE_MEM` after a misaligned `DRAW_INDEX_AUTO` word (first payload `0x82C40040`). Clean run `work/logs/pg_ok.log` exits 0 (1463 flips, scripted stick at 72/76 s, 8 refused qsorts); 16 frames are in `out/frames/pg_ok/` (not viewed). Earlier viewed frames `/tmp/b77cap/flip-1280,1360,1400.png` show the full tutorial board/pegs/HUD with no bands; `flip-1300,1320,1340,1380,1420.png` are still mostly white/sparse. Build warning-clean; `test_pm4_walk` passes; full `ctest` not run. Open: remaining white/sparse alternation, intermittent 52 s stall, B63 leading cell, real PSN catalog. Supersedes the B77 band reading.
- Previous stop (pf): **Gate 3 is NOT MET; B75 is reclassified as input-driven and Singleplayer now reaches the world map and tutorial level.** `SingleplayerModeState+0x118=0x9` is the normal active StoryMode state; the white screen was the 500 ms `FadeScript`, then `SayScript` waited for input. Continuing the pad script with Cross at 43/52/60/68 s runs AreaProgressionState -> StageProgressionState -> Level and reaches the Singleplayer world map (`out/frames/pf_ok/flip-1800.png`) and the tutorial level with "AIM WITH THE LEFT STICK" (`flip-2160.png`). The scripted pad now accepts optional stick axes `ms:mask:lx:ly[:rx:ry]` (`modules.h:514-535`, `p2input.c:45-66,100-119`, `libpad.c:413-420`); in the fresh 95 s guest run (`work/logs/pf_ok.log`, exit 0) the guest read scripted `lstick (0,128)` at 72 s (`:3119-3128`) and `lstick (255,128)` at 76 s (`:3158`). Full ctest passes 43/43. Open: B77 tutorial/aim white/black bands and sparse overlay after aim input, B63 leading cell, real PSN catalog (not faked), occasional single-colour frames. Supersedes the B75 loader/stall reading.
- Previous stop (pe): **Gate 3 is NOT MET; a fresh pad Cross now accepts the system MsgDialog and the STORE screen returns cleanly to the main menu with STORE selected.** `p2_msgdialog` accepts a fresh Cross/Circle edge (`libmsgdialog.c:212`, polled from UpdateStatus and `p2_msgdialog_draw_rgba`), the modal hides the consumed press from the guest (`libpad.c:460`) so the menu cannot re-trigger STORE, and the read-only scripted view uses the latest-step time mask (`p2input.c:69`, `libpad.c:423,450`). Focused tests `input_script` and `npwebapi` pass 2/2. Fresh 60 s guest run (`work/logs/pe_ok4.log`) exit 0: dialog open `:2970`, opening press consumed `:2973`, `accepted (pad Cross (OK))` `:3004`, GetResult `:3007`, Terminate `:3008`, only requests `...2`/`...3` (no re-trigger), frames `out/frames/pe_ok/frame-0020,0025,0026,0060.png` show the dialog then the clean menu with STORE highlighted from flip 1426, 1,603 flips presented, still running at 60 s. Open: B63 leading cell, B75 Singleplayer `+0x118=0x9` loader/white transition, occasional single-colour frames, real PSN catalog (not faked).
- Previous stop (pd): **Gate 3 is NOT MET; plain Cross on the default STORE now reaches the store's offline error screen instead of self-closing.** Ported `libSceNpWebApi` (11 imports: signed-in context, request ids, honest `NOT_SIGNED_IN 0x80552907`), `libSceMsgDialog` (5 imports: polled system/user dialog state machine, `TRC_EMPTY_STORE` -> "No product available in the store.", RGBA modal panel drawn in `p2_vo_present_flip`) and `libSceNpCommerce` (7 imports: polled offline dialog, store icon). Tests 42/42 (43/43 with `pass_commit`), build warning-clean. Fresh 45 s guest run (`work/logs/pd_store.log`): Cross at 33.025 s, MainMenu+0x48 4->5->0->1->0 gate writes, `sceNpWebApiSendRequest` `NOT_SIGNED_IN`, `sceMsgDialogOpen mode 3`, front manager state 2 with `StoreStateController[+0x19]=1`, overlay drawn; captured store frame flips 1400-1429, 40.5 flips/s, flip 1420 = 21,124 colours, 100.0 % non-black. Open: B63 leading cell, B75 Singleplayer `+0x118=0x9` loader/white transition, pad accept for the system dialog, real PSN catalog (not faked).
- Previous stop (oy): **Gate 3 is NOT MET; the title path now runs at 60 fps.** The readable-span
- Current stop (oy): **Gate 3 is NOT MET; the title path now runs at 60 fps.** The readable-span
  table in `p2_mem_readable()` is cached (a 20 ms rebuild floor, atomic lock), removing a
  per-call `/proc/self/maps` parse from `front_mapped()` on the flip path
  (`front_module_begin` 53.56-59.36 ms -> 0.01 ms). BC3/linear textures and Vulkan images are
  cached by content hash (8-entry caches, validation once per decode epoch; BC3 uploads
  923 -> 2), per-draw shader prints are gated behind `P2_GPU_SH_TRACE`, and vertex stream copies
  are clamped. Final 45 s run: 2,078 flips, 59.7 flips/s over the presenting span, last 16 flips
  median 16.7 ms (59.92 flips/s); 20 s headless probe 59.1 flips/s, exit 0. `out/frames/current`
  (8 contiguous frames, flips 600-607 at 1920x1080): 8 of 8 title frames, median 1,285 quantised
  colours, 100.0 % lit, colour ratio 0.943 against the reference. B63 (leading text cell), the
  screen-install/level path and unsupported tiling/format/GCN paths remain open.
- Previous stop (ox): **Gate 3 is NOT MET; the translated presenter has persistent cached
  readback, a two-slot draw ring and bounded texture-image lifetimes.** `[gpu-cost]` measured
  host readback 68.55-71.72 ms before -> 0.54-0.60 ms after (persistent `HOST_CACHED` staging);
  two-slot translated draws removed the per-draw fence wait; releasing the replaced 2048x2048
  BC3 texture images stopped the `amdgpu` command-submission ENOMEM (256 tracked images,
  5.25 GB before; kernel ENOMEM at 02:54:03 preceded the 02:54:31 Freebuff SIGBUS coredump).
  Final runs exit 0 with 682/632/388/362 flips all from the translated target and no kernel
  amdgpu ENOMEM after 03:09; the hardened final build ran 695 flips (median 90.2 ms, 11.08/s)
  with tracked slot fences, serialized headless/swapchain draws and slot waits in destroy. `out/frames/current` (8 contiguous frames, flips
  485-492 at 1920x1080): 7 of 8 title frames, median 1,334 quantised colours, 100.0 % lit,
  colour ratio 0.979 against the reference (ow: 0.984). Title phase median 81.0-84.1 ms
  (11.89-12.34 flips/s; ow: 115.8 ms, 8.64 flips/s); default compose still presents the
  translated target at 1.16 flips/s. B63 (leading text cell) and unsupported tiling/format/GCN
  paths remain open.
- Previous stop (ow): **Gate 3 is NOT MET; the presenter now presents the translated Vulkan flip
  target at 1920x1080.** The headless backend canvas follows the registered scanout surface
  (`p2_vo_surface()`, 1920x1080; fallback 320x200), and `sceVideoOutSubmitFlip` copies the
  presented buffer's named Vulkan target 1:1 into the registered buffer (R/B swap, alias cleared,
  fail-closed on missing target or extent mismatch, `P2_GPU_PRESENT=0` disables). Final-binary
  guest run at flip 450: 548 flips, 8 frames, 7 of 8 title frames at 1920x1080, median 1,340
  quantised colours at 1280x720, 100.0 % lit, colour_ratio 0.984 against the reference (software
  presenter in (ov): 0.780); one white flash frame, as the reference has. The title phase runs
  at 8.64 flips/s (median 115.8 ms), not 60 fps; B63 (leading text cell) and unsupported
  tiling/format/GCN paths remain open.
- Previous stop (ov): **Gate 3 is NOT MET; the translated Vulkan path renders the title chain.**
  `CB_COLOR0_BASE` named targets (persistent images, first-use clear, LOAD), target sampling via
  T# base match, SrcAlpha/OneMinusSrcAlpha blend from `CB_BLEND0_CONTROL` bit 30 and the guest
  viewport now run in the translated path; `VGT_PRIMITIVE_TYPE` moved to `writeUConfigReg`.
  Real run at flip 450: readback reads flip target `0x1fc768000` with 22,676 named-target draws,
  554 target-sampling and 21,703 blended draws; the captured 320x200 target is the title (543
  quantised colours, 100.0 % lit). The presenter still reads the software composed page. Next:
  wire the translated flip target `0x1fc768000` at the title into `sceVideoOutSubmitFlip` so the
  presenter reads the Vulkan-rendered target instead of the software composed page, then verify
  full 1920x1080 output.
- Current stop (od): **Gate 3 is NOT MET; the presented title now filters as the guest asks.** The
  software sampler read every draw at the nearest texel while the draw's own sampler descriptor asks for
  bilinear: both S# words this title binds read `xy_mag_filter` 1 / `xy_min_filter` 1 over 68,578 sampled
  draws, so the cloud layer came out in 4x4 blocks. `quad_texel()` filters now, and the geometry replay
  stores the bytes it wrote instead of a texel index, so replay and record cannot disagree. Measured A/B on
  one machine: 7.8 flips/s and a 2,123.9 ms heaviest submission with the filter, 8.1 and 1,797.5 ms with
  `P2_GPU_FILTER=0`; 10 dumped title frames at median 1,293 colours, 100.0 % lit, colour ratio 0.949 against
  the reference's 1,362. Supersedes the (oc) reading only for the frame path; the front-end stop is unchanged.
- Next measurement (od): run `P2_GPU_COMPOSE_STATS=1` over a 75 s run and attribute the title submission's
  ~2.1 s to its stages and draw classes, then take the largest one - the blended full-target fades that run
  through the per-pixel loop - to the row path.
- M1 and M2 are done. M3 is in progress (80 %), M4 in progress (70 %), M5 in
  progress (10 %), M6 in progress (25 %). Source: [boot-progress.json](boot-progress.json).
- Current stop (jq): **Gate 3 is NOT MET. The fade's own state machine is measured, and it is not
  stuck at state 3.** A repeatable INT3 probe (`P2_BREAK_HIT_CAP`, 64/128 hits at `0x351c0d`) plus a
  4-byte timer read shows the pending `FadeToBlackTransition` running state 2 (timer 0→500 ms), state 3
  (timer 0→500 ms again), then state 4 for 60 reports while it waits on its target's `vt[0x50]`; the
  pending then clears and `cur` becomes the target (`vt` `0x40c2bde0`). The earlier `elapsed=0.0`
  reading was a reader bug: `p2_read_qword` rejected the naturally 4-byte-aligned field at `timer+0xc`.
  A plain 25/45/60 s run still holds switch state 1 (507/535/548 flips), so the state-2 edge is late; the
  probe run reaches it at flip 518 (`+0x1c=1`) and the App pump then skips on `OrbisProfileData+0xb0` bit 0 = 0
  (`0x403b1460`, 0 hits). Supersedes the unrecorded state-3-stuck reading, not an earlier entry.
- Next measurement (jq): name the pending fade's target class (vtable `0x40c2bde0`) and its `vt[0x50]`
  readiness, whose duration varies (immediate in `jq15`, 60 reports in `jq23`) and has not cleared in a plain
  run.
- Previous stop (do): **the verification instrument is repaired; Gate 3 is NOT MET.** `P2_FLIP_EVERY`
  used to write the registered flip buffer without checking it holds a frame, so captures were pure black
  (46 of 46 PNGs of 1 colour `00000000`, `out/tm1`). It now reads the guest's own recorded composed page
  (`p2_gnm_present_source()`), and the first honest capture (`out/au6/flip-0444.png`, 100.0 % lit, 161
  colours, viewed) shows the title's white page, a faint sunburst and the blue PLAY pill with its label
  clipped to `LAY` — a new, now-visible fidelity blocker. The switch is still at state 1.
- Previous stop (at): **Gate 3 is NOT MET, and the front-end route is now closed by evidence.** All ten
  `call *0x1c8(%r…)` sites in the image were enumerated; each dispatches its own class and none is a
  `Sexy::TitleStateController`, so slot `0x1c8` (`0x40353900`, the only caller of the phase writer
  `0x40353960`) is dead code for the object the app built at `0x402fa73b`. The `[ctldump]` block that read
  `ctl+0x310`/`ctl+0x318` past that 0xa8-byte object is deleted. Frame unchanged (`a2f5c083…`), 54.2
  flips/s.
- Previous stop (as): **Gate 3 is NOT MET.** The controller's real size is known now: `0x402fa700`
  allocates it (`0x402fa73b: mov $0xa8,%edi`, ctor `0x40350980`) and stores it at `[switch+0x88]`, so it is
  a **0xa8-byte** `Sexy::TitleStateController` that has no `+0x308`/`+0x330`/`+0x338`. The port had been
  calling the "container ctor/loader" on `ctl+0x308` — out of bounds — and reading a neighbouring heap
  block as a 10-record table; that code is deleted. The phase writer the switch waits for (`+0x1c == 1`)
  lives in a larger class the guest does not construct on this path. Frame unchanged (`a2f5c083…`), 54.6
  flips/s.
- Previous stop (ar): **Gate 3 is NOT MET.** This pass fixed a real defect outside the blocked loop:
  `sceSaveDataDirNameSearch` read the condition's `titleId`/`dirName` as inline 32-byte strings, so the
  second overwrote the first, and it answered from a comment instead of a store. Both are fixed: the fields
  are pointers, and a host-backed store (`user/savedata/<user>/<title>/<dir>`) now answers with real
  directory names, patterns, sort order and `hitNum`/`setNum` (unit-tested, 2/2). The guest does not call
  it yet because the front end still stops at state 1 (B12). Frame unchanged (`a2f5c083…`), 55.0 flips/s.
- Previous stop (aq): **Gate 3 is NOT MET. RTTI names the objects and retires the pump theory.**
  `[switch+0x88]` is `Sexy::TitleStateController` (vtable `0x40c37300`); the update `0x40002f70` and its
  pump `0x40014030` belong to `CPopNetOrbis` (vtable `0x40c16f00`), and that update does run but skips
  its pump at `0x40003111` while `Sexy::OrbisProfileData`'s slot `0xc0` answers 0. So `0x40014030` was
  never the title's dispatcher, and `TitleStateController` slot `0x1c8` (`0x40353900`, the only caller
  of the phase raiser) still has no dispatcher in the image. Frame unchanged (`a2f5c083…`), still the
  title screen; default 16 s 55.7 flips/s.
- Previous stop (ap): **Gate 3 is NOT MET. The front end leaves state 0 only on a pad press, and
  state 1 never leaves because its gate is phase `1` and nothing sets it.** Measured: the object at
  `[switch+0x88]` has vtable `0x40c37300` with slot `0x1b8` = find-tutorial-by-name, `0x1c0` = reset
  and `0x1c8` = the message handler that alone calls the phase raiser `0x40353960`; the only
  dispatcher of those slots is the per-frame update `0x40014030` (`call *0x1c8(%rax)` at `0x40014218`,
  queue at `0x40c53270`), and traps at `0x14030`/`0x141c2`/`0x14200`/`0x14218`/`0x353900` report no
  hit, so it never runs. A scripted 400 ms Cross at 7000 ms does move state 0 -> 1 through the app's
  own handler (press costs nothing: 55.9 vs 55.7 flips/s at 16 s). Frame unchanged
  (`a2f5c083…`), still the title screen.
- Previous stop (ao): **Gate 3 is NOT MET. The `+0x88` object is a tutorial director, and its tutorial
  name has no producer in the image.** The name member (`ctl+0x20`: buffer `+0x28`, length `+0x40`) is
  written by exactly one function, the reset `0x40353850`, and only with the empty literal
  `0x40968c38`. `0x40353470` is *find tutorial by name* (its error text is
  "[ERROR] Couldn't find tutorial by name: %s"); it sets phase `3`, which is the value the switch's
  state-1 gate tests (`0x403538d0`). No code in the image calls `0x40353470`, `0x40353850`, `0x40353960`
  or vtable slot `0x1c8`, so the caller that picks a tutorial is missing. The port now skips the lookup
  while the name is empty (a call that can only fail), keeps the 10-record table loaded, and holds
  55.2 flips/s with the frame byte-identical (`a2f5c083…`).
- Previous stop (am): **Gate 3 is NOT MET. The controller's widget table is real now; its name key is
  empty.** The table at `[switch+0x88]+0x308` was empty because its constructor had never run: the flag
  at `+0x20` held a stale byte and the loader `0x40359150` returned at `0x40359173`. The port now runs
  the class's ctor `0x40359130` then the loader, and a fresh run reports **10 named records** (`Aim`,
  `Fire`, `BallCounter`, `FreeBallBucket`, `Multiplier`, `FreeBallMeter`, `Nudge`, `SlowAim`,
  `PauseMenu`, `SpeedUp`) where it had none, at 44.5 flips/s with the frame byte-identical. Still open:
  the lookup key `&[ctl+0x20]` is empty, so `+0x48` stays 0 and the phase raiser is skipped (B12).
- Previous stop (ak): **Gate 3 is NOT MET. The scene registry is empty.** The TitleStateController's
  lookup `0x403598a0` scans an array of 0x150-byte records at `[ctl+0x308]` (begin `+0x310`, end
  `+0x318`); a run measures `begin == end` — **0 records** — so it returns 0 before any name compare,
  `+0x48` stays 0, and the phase raiser builds a stand-in scene (`+0x330 = 0x40cb09a0`). The (aj)
  opt-in that reached state 2 is removed because it blanked the frame at 10 flips/s; the default
  build is unchanged (state 1, title drawn, flip-260 `sha256 a2f5c083…`, exit 0).
- Previous stop (aj): **Gate 3 is NOT MET. State 1 waits on the TitleStateController's phase, and the
  port can raise it — at a cost.** The phase raiser `0x40353960` has one caller, the message tail
  `0x40353952` in `0x40353900` (vtable slot 0x1c8), which no dispatch in a run reaches; the class's own
  initialisers (`0x40353d80`, `0x40353420`, `0x40353470`) never run, so `+0x338` holds `0x10` and `+0x48`
  holds 0. With `P2_CTRL_ADVANCE=1` the port runs those four guest functions and a fresh run reaches
  `[ctl+0x1c] = 1` and switch state 2 (`out/logs/mv9.log`), but the scene built into `+0x330` is
  `0x40cb09a0` (a data-segment address, not the title scene), the frame blanks
  (`out/mv-cap/flip-0320.png`, 1 colour at 0.0 % lit) and the flip rate falls 44.4 -> 10.8/s. So the
  switch stays on by default and the frame is the title at 44.4 flips/s.
- Previous stop (ai): **Gate 3 is NOT MET. The screen switch advances from 0 to 1 on its own gate; it now
  waits in state 1 on a controller that is never updated.** The front-manager module is begun through the
  guest's own begin `0x402ecff0` (`src/runtime/modules/libgnmdriver.c:16266`, `front_module_begin()`), so
  `module+0x3c = 1`, `record+0x6ee = 1` and gate `0x402ece70` answers true: a fresh 20 s run shows
  `state(0x220)=1` with `p1=1 p2=1` (three runs, exit 0, 43.9 flips/s). The switch now waits in state 1
  (`0x403000e6`) for `[switch+0x88]+0x1c == 1`; that controller (class `0x40c37300`) receives **zero stores**
  over its 0x220 bytes in a whole run (write watch), and the phase store `0x40327274` gets 0 hits, so the gap is
  a missing update call from its owner, not a missing value. Captured `out/ma-cap/flip-0460.png`: still the
  title screen, but the less-bloomed frame of its own fade (1,380 colours at 100.0 % lit against the (lz)
  baseline 1,433, colour ratio 0.960); an unaffected frame stays byte-identical (`sha256 a2f5c083...` at flip
  260). Calling the gate from the port faults once the guest detaches `module+0x30`, so the port reads its terms
  and never calls it.
- Previous stop (lz): **Gate 3 is NOT MET. Input is delivered; the app's screen switch is in state 0.**
  The pad is polled for the whole run, 37.8 reads/s over a 13.77 s span (longest gap 1.51 s, the title fade's
  stall), and a held Circle press reaches the guest's own key-event poster `0x406240f0` (0 hits without a
  press, 1 with it) yet changes no draw. The switch `0x403000a0` is in **state 0**, not state 1, and its gate
  `0x402ece70` reads `p1=0 p2=0 p3=0 p4=0 p5=0`: the record never reports loaded (`+0x6ee`=0) and the
  front-manager module's begin never ran (`+0x3c`=0), while the load did finish (`app+0xb8e`=1). The switch's
  later wait `[+0x88]+0x1c == 1` is 0 for the whole run and `0x40352660([+0x88])` is 1, which supersedes
  (cg)'s 0. The guest asks `sceSystemServiceParamGetInt` for id 1 only, so no enter-button answer is missing.
  A fix ships with it: the per-pixel stage rules are inlined in the barycentric loop, so the title fade's
  longest submission fell 1493.0 -> 1260.9 ms (-15.5 %) with the frame byte-identical
  (`sha256 a2f5c083...` at flip 260). Frame diff: port `out/lz-settled` (flip 460) 1,316 colours at 100.0 %
  lit vs reference 1,361 at 100.0 %, colour ratio 0.967.
- Previous stop (ja): **Gate 3 is NOT MET.** The diagonal seam is fixed at its source: a quad's second triangle
  kept 2,157 pixels of ~333,000 because the scanline crossing used a reversed denominator
  (`libgnmdriver.c:8624`); after the fix it keeps 334,348 and the letters, sunburst and PLAY pill continue
  across the diagonal, with the pill's right cap painted (52 rows to x 1156, reference ~51 to ~1155). The
  faint straight background wedges over the title sky are fixed by raising `P2_QUAD_MAX` from 6 to 32 so
  triangle-list draws (`prim=4`) with 9/12/15/18 records (fan from vertex 0, apex repeated every triple) paint
  all their triangles. Frame diff at flip 560/570: port median 1,551 colours at 99.8 % lit vs reference median
  1,361 at 100.0 % lit, colour ratio 0.877. Wedge metric (theta 15 rho 420): iz630 22.67 -> ja-fix6 2.50
  (reference 3.17). A captured frame (`out/ja-fix6/flip-0560.png`) now carries the title screen image rather
  than the texture atlas sheet. Gate 3 requires a phase-matched frame whose own image is the title screen at
  colour ratio 1.0.
- Previous stop (iz): **Gate 3 is NOT MET. The straight diagonal seam is fixed at its source:** a quad's second
  triangle kept 2,157 pixels of ~333,000 because the scanline crossing used a reversed denominator
  (`libgnmdriver.c:8624`); after the fix it keeps 334,348 and the letters, sunburst and PLAY pill continue
  across the diagonal, with the pill's right cap painted (52 rows to x 1156, reference ~51 to ~1155). Faint
  background wedges remain.
- Previous stop (gt): **the presented frame is no longer a cleared buffer.** A
  present copy the composition's repeat rule answered used to return 0, and `compose_try()` reads that
  value as "this draw composed the buffer", so the flip's repair path refilled the buffer from an empty
  source. Measured A/B at guest draw 19,000 (`P2_FLIP_AT_DRAW=19000`): **1,471 colours at 99.7 % lit**
  with the fix against **1 colour at 0.0 % lit** with only that change reverted, ratio 0.925 against the
  reference's median 1,361 at 100.0 %. The picture is the UI glyph atlas under a white page, not the
  title screen, and the app still installs no screen (fz).
- Previous stop (fz): **the producer chain is closed with no unmeasured lead.**
  The last named builder `0x40765400` is a wide-string assign into message `+0x18` (**15 hits**, 6,563,538
  faults elsewhere) with 463 callers, not a type writer. Its only caller among the senders, `0x40303ae0`,
  writes the literal `5` (**2 hits**; send site `0x40303c59` **1 hit**). The app's message funnel
  `0x402fb300` took **5,000** deliveries with nine types and never `0xc`. The switch `0x40806df0` reads 0
  hits (236,805 faults elsewhere) and `phase(0x1c)=0` in 14 of 14 samples. The frame at flips 1000-1002 is
  the sprite sheet (4,849 colours, 65.7 % lit).
- Previous stop (fy): **the producer door is closed by measurement.** The app's message entry `0x402fb300`
  received **5,000** messages in 40 s with nine types (`0x1` 1,258, `0x2` 1,257, `0x3` 1,239, `0x23`
  1,239, `0x5` 2, `0x4` 2, `0x9` 1, `0x8` 1, `0x6` 1) and never type `0xc`. The image's **264** send
  wrappers (immediate type store plus `call *0x28`) contain no type `0xc`. The switch `0x40806df0` reads 0
  hits (239,059 faults elsewhere) and `phase(0x1c)=0` in 21 of 21 samples. The frame at flips 1000-1002 is
  the sprite sheet (4,849 colours, 65.7 % lit). Gate 3 stays **NOT MET**. (fy) also corrects (fx):
  `0x40806620` is a vector push, not a registration call.
- Previous stop (fx): **the producer chain ends at the message.** The app subscribes to type `0xc` (the
  initializer at `0x4034ffc4` registers `0xa`-`0xe` through `0x40806620`) and its switch sits in mode 1 in
  14 of 21 samples, but the handler `0x402ff510` is entered 40 times with types `0x3`, `0x5` and `0x23`
  only. The type-`0xc` branch `0x402ff586` reads 0 hits (532,587 faults elsewhere) and the switch
  `0x40806df0` reads 0 hits (231,907). No image site stores the immediate `0x71` payload (0 32-bit, 0
  16-bit), so the sender computes it at run time and never runs. `phase(0x1c)=0` in 21 of 21 samples. The
  capture window was extended to flip 1000 and the frame is unchanged: the sprite sheet, 4,849 colours at
  65.7 % lit. Gate 3 stays **not met**.
- Previous stop (fw): **the title gate is one missing message.** The app's screen-switch handler
  (`0x402ff57f`) runs, but the type-`0xc` message with payload `0x71` that reaches its call to
  `0x40806df0` never arrives: `0x402ff586` reads 0 hits with 802,843 faults elsewhere on the page, and the
  switch itself reads 0 hits with 351,073. The controller's message entry does run (40 hits, types
  `0x2`/`0x5`/`0x23`, never `0xe`) and its flag and state setters read 0 hits. The router is found with
  index 1 and an 8-record table. Gate 3 stays **not met**; the captured frame at flips 500-502 is the
  sprite sheet (4,849 colours, 65.7 % lit).
- Current stop (fv): **the frame is the guest's own work and the title is never built.** The 2048x2048
  `dfmt 37` page `0x01e71380` decodes to a white alpha mask (independent BC3 decode of its raw bytes: RGB
  `(255,255,255)` on all 4,194,304 samples), so the 128 MB white frame is the guest's own full-target quad.
  Gate 3 stays **not met** because `[gate]` reads `phase(0x1c)=0` in 30 of 30 samples of a 40 s run: the app
  never installs the front-end screen, so no title scene exists to draw.
- Current stop (fu): **at the same flip the allowance decides between the atlas and a white page.**
  With the flip buffer really written (`P2_GPU_PRESENT_ALIAS=0`), flip 500 presents 4,849 colours at 65.7 % lit
  at 8 MB and one white colour at 128 MB. The new `P2_FLIP_TAIL` names the draw: a full-target quad of the
  2048x2048 `dfmt 37` page `0x01e71380`, UV 0..1, blend 0, writes white (`#23431`), and the last quad copies that
  surface into flip 0. Neither picture is the title; whether the page's decode or the guest is white is next.
- Current stop (ft): **the composition allowance decides the frame.** 190,732 of 200,000 draws are
  skipped against an 8 MB per-flip allowance, smaller than one 1920x1080 target (8.29 MB). Raising it
  to 512 MB turns the atlas sheet into a flat colour, so the draws after the atlas are real and the
  budget was hiding them.
- Current stop (fs): **the asset stream stops mid-file.** `[fios]` moves 322 MB in the first 30 s and
  128 KB in the next 30 s, `FinishLoadThreadProc` exits, and the app then only polls
  `sceSystemServiceGetStatus`. Submissions are not dropped: 6,000 flips and 1,780 command buffers.
- Current stop (fr): **the guest asks for the sheet.** Every textured draw's own T# and UV rect are
  what the compose samples (`[cend]`), and the last atlas draw is one full-target blit of the
  4096x4096 page at UV 0..1 into `0x01f88900` (#60988). The run's last sixteen textured draws are all
  buffer-to-buffer copies, so no UI geometry is submitted after it.
- Current stop (fq): **the composite is the atlas, not empty.** The vertex fetch resolves every
  attribute of the composite draws (`dfmt 13` positions, `dfmt 11` UVs, stride 32, base
  `0x6001fb9f8000`), and `P2_TARGET_PPM` at run end reads 1,361,568 non-black of 2,073,600 in
  `0x1f88900`. The frame is a stack of opaque full-target quads whose last layer is the atlas page.
- Current stop (fo): **the composite draws fetch a zero quad.** A frame's 2,893 draws into
  `0x01f88900`/`0x01f9bf80` all record `quad (0,0)-(0,0) uv MISSING ... SKIPPED`, so those targets stay
  empty (`P2_TARGET_PPM`: `0 non-black of 2073600`), the page draw is the only content that reaches a
  flip buffer, and the picture is the atlas sheet at 61 s and at 120 s alike.
- Current stop (fm): **the page texture has no writer and no neighbour writer.** `P2_TEX_PROV=1e71380`
  reports `other colour targets in the same 1 MiB region (0x1e..): none`, so the write side is not naming
  the page by a different base: the atlas is upload-only data and the page draw is sampling the correct
  content of that texture. What is left is whether the draw names that texture at all; its bound program
  word decodes with no `IMAGE_SAMPLE`, but the word is a trampoline, so gating on the flag blacked the
  capture (`frames=39 coloured=0`) and is reverted. Ghidra (`scripts/ghidra.sh`) now reads the guest image.
- Current stop (fl): **the shared head quad is guest-written, so the geometry rule is right.**
  A write watch on records 0..5 of the position buffer (`0x6001fb9f8000`, 192 bytes = six 32-byte records) reports
  `store 1 at 0x6001fb9f8000 ... during libc.memcpy from guest 0x3a1ccd`: the head is written during the run, not a
  template, so 1,481 draws per frame really do read a quad the guest wrote for them. The frame stays the page (2,145
  colours at 65.4 % lit) because the page draw samples a texture that nothing renders into. `P2_WRITE_RANGES` went
  from 2 to 4 so a late GPU probe can arm at all.
- Current stop (fk): **no draw state separates the page draw from a sprite, and 1,481 draws share one quad.**
  Both are `IT_DRAW_INDEX_AUTO` (op 0x2d, count word 6), so there is no index buffer; both bind the same position
  descriptor (base `0x1fa3f0000`, 65,536 records); both decode the same guest transform. The only measured difference
  stays where (fj) found it (the sprite's window holds its own quad, the page draw's a 2x2 patch with UV 0,0), and
  `of 4096 recorded draw(s), 1481 read the buffer head (vertex 0)` - one full-target quad with UV 0..1, read by 36 %
  of the frame's draws. Frame diff: 28 of 122 coloured, lit-only median 65.4 % vs 100.0 %, ratio 0.001.
- Current stop (fj): **the transform is the same for both draws; the geometry source is not.**
  Both the sprite and the page draw decode the *same* guest transform from `SH 0x54` (base `0x07a005c4`, four records,
  bytes `3a888889 ... baf2b9d6 ...`, i.e. `2/1920` and `-2/1080`), with no substitution. The sprite's base vertex
  `0x232` holds its own 17x35 quad with UV `0.8174..0.8257`; the page draw's base vertex `0x2f8` holds a 2x2 patch at
  `(750,997)` with UV `0,0`, so the decode falls back to the buffer head and reads a full-target scaffold with UV 0..1.
  Removing that fallback blacked the capture (73 frames, 1 colour, 0.0 % lit) and was reverted. Frame diff: 29 of 123
  coloured, lit-only median 65.4 % vs 100.0 %, ratio 0.001.
- Current stop (fi): **the page blit that covers the frame is the guest's own draw, and its page is never rendered.**
  Provenance beside every recorded draw settles it: `route 2`, viewport `as the guest wrote` from `0x10f` with raw
  words `44700000 44700000 c4070000 44070000` (960/960/-540/540), quad from the guest's attribute 0, UV from
  attribute 1, `CB_TARGET_MASK 0xf`, and no `SUBSTITUTED` anywhere in the frame. `P2_TEX_PROV=1e71380` reports
  **0 draws** naming the page as a colour target over the whole run, so the page is static. The sprite and the page
  draw carry *identical* vertex attributes, descriptors, viewport, scissor and mask, so their different placements sit
  in the vertex-stage constants. Frame diff: 63 of 121 coloured, median 2,145 at 65.4 % lit vs 1,361 at 100.0 %,
  ratio 0.634.
- Current stop (fh): **the presented surface's last writer is an opaque full-screen page blit.**
  `P2_SURF_TRACE=18000` records, in stream order, every draw that names the surface the present copies. The sprite
  draw is `#17989`: quad (964,929)-(981,964), uv (0.8174,0.4624)-(0.8257,0.4795) of the 2048x2048 page, blend 0.
  The last writer is `#18024`, drawn after it in the same submission: quad (0,0)-(1920,1080), uv 0..1 of the same
  page, blend 0, same scissor and viewport. It replaces the sprite. Nothing in the frame writes the page it samples.
  The frame is therefore still the sheet. `frame_compare`'s medians were measuring the pre-load black flips; the
  last frame reads 2,145 colours at 65.4 % lit (5-bit) or 41,437 at 65.7 % (8-bit).
- Current stop (fg): **the size register reads 1920, and the (ff) `240x240` reading is withdrawn.**
  `0x0ef000ef` is `CB_COLOR0_SIZE` register `0x319`, and the port's own decode is
  `Pitch() = (tile_max + 1) << 3 = (0x0ef + 1) * 8 = 1920`: the target is 1920 pixels wide, as the port composes.
  The (ff) claim that it reads 240x240 was a misread of the eight-pixel tile fields and is withdrawn in the (fg)
  BOOTLOG entry. What stands: the copies' count fix, `u 0..1 v 0..1`, and the picture at 41,437 colours / 65.7 %
  lit, still the texture sheet. Next: print every draw that writes the presented surface in one frame, to name the
  writer that lands last.
- Current stop (ff): **the surface copies read a count that is the next packet's header.**
  The copies that ping-pong the two 1920x1080 surfaces carried 3,221,321,984 as their vertex count - the word is
  the header of the packet that follows (`c0012d00 c0017900 00000242`). The UV rect scan read 32 records of a
  four-record window and returned a 4063x2499 crop of the source, stretched over the target. `sane_nverts()` now
  falls back to one quad and `compose_blit()` uses that count, so those copies take `u 0..1 v 0..1`. The presented
  frame changed from 37,374 colours at 48.0 % lit to **41,437 at 65.7 %**, and it is still the texture sheet.
  Next: those copies are composed into 1920x1080 while their own `CB_COLOR0_SIZE` reads 240x240. `ctest` 22/22,
  build warning-clean, 59.9 flips/s.
- Current stop (fe): **the constants window is followed one level down, and the corners land on the viewport.**
  The 64 bytes at the constants binding can be the submission's own command words
  (`00000018 00000000 00fff000 01500000`), which read as denormals: the x scale becomes 3.4e-44, so every
  corner takes the viewport offset and the quad is one vertical line. The window's own last dword group names
  the buffer that holds the transform (`0x07e013b4`, stride 16, 4 records), and `quad_matrix()` now uses it
  when the window does not read as a transform. Draw #87's dump spans `(0,0)-(1920,1080)` where it read 960
  before. The picture is still the atlas page (41 of 116 flips coloured, best 2,145). `ctest` 22/22, build
  warning-clean, 60.0 flips/s; next: name the last writer of the presented surface.
- Current stop (fd): **one texture input, and the same draw prepared twice.**
  The pixel program has exactly one `IMAGE_SAMPLE`, whose descriptor is `s4..s7`; `s12..s15` is its sampler, so
  the composition's single texture is correct and the (fc) reading of "three inputs" was wrong. The presented
  picture is a 1:1 copy of the composed 1920x1080 surface into a registered flip buffer (`draw #8` samples
  `0x1f9bf80` and writes `0x01fc7680`). What is left is inside the port: `quad_prepare_from()` puts draw #87's
  corners on `(0,0) (1920,0) (0,1080) (1920,1080)`, while the draw-dump site prints six records for the same draw
  that all land on `x = 960` - two preparations, one of them wrong. `ctest` 22/22, build warning-clean,
  60.1 flips/s; next: find that second preparation site and say why its matrix differs.
- Current stop (fc): **the rect on screen is the guest's own, and the picture is the atlas page itself.**
  `P2_GPU_UV_DUMP` reads the attribute slots the guest fetches: positions `(0,0) (1920,0) (0,1080)
  (1920,1080)`, UVs `(0,0) (1,0) (0,1) (1,1)` - the full-target quad is the guest's, not the port's
  inference. The load edge fires at flip 414, and every captured flip from 770 to the end is **one identical
  image**, 37,374 colours at 48.0 % lit, which is the texture atlas laid out in atlas coordinates. The page
  draw's pixel data names three resource groups (a 4096 atlas in `s4`, a 1920x1080 surface in `s8`, constants in
  `s12`) where the composition applies one texture plus a tint. `ctest` 22/22, build warning-clean, 55.2 flips/s;
  next: count the pixel program's `IMAGE_SAMPLE` instructions and the T# each names.
- Current stop (fb): **the vertex program's constant window is settled, and it is the one the port draws with.**
  The bound program's four `S_BUFFER_LOAD_DWORDX4` carry `sbase = 4`, and the reference reads SMRD's SBASE in
  units of two SGPRs (shadPS4 `scalar_memory.cpp:60`/`:83`, orbital-qemu `gcn_parser.c:965`, Ryty
  `RdnaMemoryOpDecoder.cpp:416`), so the window is SGPR 8 = SH 0x54, which is what the guest writes and what
  `quad_matrix()` reads. `xf_vs_constants()` now names it. The page draws carry the projection and the 4096 atlas
  `T# 0x01e61380`, so the page is the guest's own command; a UI draw's window content is its own bytes too
  (unchanged over the next six draws), so the (fa) nested-descriptor candidate stays reverted. `ctest` 22/22,
  build warning-clean, 57.6 flips/s; next: read the submit address and app state of the flip that presents the
  page draw.
- Current stop (fa): **the draw's constant data carries no sprite rect, and a UI draw's window is a
  descriptor table, not a matrix.** `P2_GPU_CONST_DUMP` reads the four VS user-data windows of a draw:
  `SH 0x4c/0x4d` is the vertex body pointer, `SH 0x4e/0x4f` the attribute table pointer, `SH 0x50..0x53`
  zero, and `SH 0x54..0x57` a 4-record, 16-byte-stride buffer. For the composite draws that buffer holds
  the pixel-to-NDC 4x4 (`0.00104167 ... -0.00185185 ... -1 1 0 1`); for draw #1686 it holds a table of
  descriptors whose dword 2 names the same 4x4 at `0x07e01388`, so the port reads a table as a matrix, the
  quad becomes `(-3813915,540)-(960,1080.3)` and it covers no pixel. No window carries a coordinate pair.
  Following the nested 4x4 was measured twice and reverted (best 2,332, medians 1 and 2,145). `ctest` 22/22,
  build warning-clean, 58.4 flips/s; next: read the SGPR window the vertex body at `0x6000007ffff88` loads
  its constants from.
- Current stop (cj): **the load finishes, and the gate's only closed term is the missing screen.**
  `FinishLoadThreadProc` (`0x40178dc0`) runs on a `std::thread` (its return address is the trampoline
  `0x404b9a6f`) and its tail `0x40179012` writes `0x101` into the app's loading pair; the transition is
  printed as an edge (`[app] present loading edge 0x0 -> 0x101 (load finished) at flip 397`) because a
  once-a-second sample missed it. Gate term `D = (app+0xb8e == 0)` cannot be 1 (one writer, the `App`
  ctor at `0x40176477`), so the gate `A && B && ((C|D) & E)` reduces to `A && B && C && E`; after the
  load it reads `A=1 B=1 E=1 C=0 D=0` with `module+0x30 = 0`, so `C` - a current screen whose
  `vtable[0x40]()` reports ready - is the wall, and `0x402f61a0`/`0x402f61d0` still measure 0 hits with
  the trap in force at 30 s. `ctest` 21/21, build warning-clean, 56.0 flips/s; next: name the store that
  clears `module+0x30` after the load (`P2_WATCH_SCREEN=2`).
- Current stop (cg): **the `+0x98` object is named and the title gate is measured end to end.**
  `P2_DUMP_VT` names it `StoreStateController` (vtable `0x40c36920`, slot `0x58` = `0x40349150` at
  `0x40c36978`), so it is the store, not the loading subsystem, and starting it would not open the
  front end. The gate is the TitleStateController phase `+0x1c`: 0, with its only raiser `0x40353900`
  (slot `0x1c8`) never dispatched; the type-1 message that does arrive is refused by the countdown
  `[ctl+0x34] = -1`, and the model dword `[ctl+0x68]->[0]` that `0x403353a0` tests is 0. The producers
  of the type-`0x1f`/`0x1c` messages are dead code (measured zeros with the trap in force). The app's
  update loop is alive (`DoUpdateFrames` 2749 hits in 18 s). `P2_CODE_COUNT` no longer dies on an
  instruction that crosses into the armed page (405 stepped, run exit 0). `ctest` 20/20; next: find the
  writer that arms `[ctl+0x34]` to a positive countdown.
- Current stop (by): **the counter's zero is checked, and the (bx) stop is withdrawn.**
  `P2_CODE_COUNT` now prints the armed page's own fault count beside its hit count, so a zero can be told
  apart from a page that was executable again: `0x40300f50` reports 2 hits with `605 fault(s) elsewhere`
  (trap in force), `0x402fb3ce` reports 0 hits with `0 fault(s) elsewhere` (not in force). With that, the
  guest is re-measured: `P2_BREAK_GUEST=402fb300` **hits**, with the controller in `rdi`
  (`vt 0x40c2fd70`), a type-5 message and `0x40303c79` as the caller, so `MainController`'s message entry
  runs and (bx)'s "it never runs" was the instrument. `ctest` 19/19, build warning-clean; next: follow the
  type-5 dispatch (`0x402ff200`) and read what it writes.
- Current stop (bu): **the full-target replay is byte-checked and 8.8 ms cheaper per flip.** The per-pixel
  tint multiply, clamp and conversion of the recorded sample are a 256-byte table per recorded tint: 5.02/4.94/
  5.00/5.00/5.05 ms against 13.89/13.78/13.74/13.79/13.85 ms, and `P2_GPU_FT_CHECK=1` reports 0 differing bytes
  over 6.2 M checked. Probes 55.8 and 55.7 flips/s, exit 0, 352 exports; flip 520 unchanged (41,037 colours,
  1,375,820 non-black before and after). The same pass measures what the composite is: the atlas draw's own
  viewport is `960 960 -540 540` with a 1920x1080 pixel-to-NDC matrix and UV `0..1`, so the guest commands the
  whole 4096 sheet over the whole target - placement is not a port substitution. Reference comparison ran:
  shadPS4 presents 175 of 180 frames (median 1,358 colours, 100 % lit) against the port's 1 of 3 (median 1
  colour). `ctest` 19/19, sweep NOT COVERED by all twenty checkouts. Next: find where the 4096 surface at
  0x1e6138000 gets its content.
- Current stop (bs): **the 50 flips/s gate is met on every sample.** The interval/CPU-clock split showed the
  composition was not what gated the rate; one full-target 1920x1080 quad sampling a 4096x4096 surface cost
  83-89 ms per flip. Its per-pixel texel index and interpolated tint are now recorded once per geometry and
  replayed (12.6-15.2 ms, same bytes), with a 256-entry exact texel table. Samples 55.5/56.2/52.0/55.5/55.6/54.5,
  flip #520 byte-identical over three runs, sweep unchanged, `ctest` 19/19.
- Current stop (br): the composition is inside its budget. `P2_GPU_FLIP_COST` showed the frame was not paying a
  steady cost but 182.6 ms in one blit - `compose_blit()`'s scaled path did a 64-bit division per pixel. Its
  horizontal map is now computed once per draw (and repeated rows are row copies), the per-quad loop is clipped to
  each triangle's own row span, and a duplicate attribute fetch is gone: composition 2.5-3.3 ms -> 1.9 ms per flip,
  blit 0.00 ms, `ctest` 19/19, determinism kept (3 x sha256 365a395e...). The 50 flips/s floor is still missed on
  most samples (mean 49.5) and the cause is measured: the guest's own frame is 17.4 ms and the host deschedules the
  composing thread (8.8 ms of one submission). Next: the reference comparison on the guest's own frame, and the
  composition moved to `gpu/`.
- Current stop (bq): the present copy is elided. The trace shows it is `blend 0, tint alpha 255`, so without a
  blend the row path writes the source rows unchanged; the flip now reads the source surface and one 8.1 MB write
  per flip (3.1 ms) is not done - 500 of 500 present copies in a run, with the elided bytes still charged to the
  allowance so the same draws run. Determinism holds (3 x sha256 365a395e..., cmp equal). The 50 flips/s bar is NOT
  met: 48.4/49.4/49.0/50.2 over four fresh samples, and with composition off the guest presents 57.6/s, so the whole
  composition (~3 ms of a 20.8 ms frame) must fall under 2.6 ms. Next: vectorise the per-quad pixel loop with SSE2
  over the same float operations per lane, or move the two chain copies to `vkCmdBlitImage`.
- Current stop (bp): the copy trace names the cost. Two full-target copies per flip (01f88900 <-> 01f9bf80 and
  one into the flip buffer plus one offscreen), 8100 KB each, 3.1 ms each at this host's 2.7 GB/s; both are
  load-bearing (the already-equal rule fired 0 times; skipping the never-sampled sink stopped the boot). Exact
  per-pixel work was cut instead - per-triangle bounds, per-row opaque/clear fast paths, non-temporal stores - and
  the run moved from 37.3 to 46.9-52.7 flips/s (median ~48) at the same 8 MB allowance. The 50/s bar is NOT met.
  Determinism is kept (3 x sha256 365a395e..., 171,640 colours, 1,375,820 non-black) and the sweep is unchanged.
  Next: print the blend/tint of the flip-buffer copy and skip it by presenting the source surface, or blit it.
- Current stop (bo): the same flip is now the same picture. The composition gate was milliseconds per wall-clock
  second, so which offscreen draws ran - and so the presented pixels - depended on host speed; it is now charged in
  bytes written per presented flip, a function of the guest's own stream. Three fresh 26 s runs at `P2_FLIP_AT=520`
  give the same sha256 `365a395e...`, 171,640 distinct colours and 1,375,820 non-black each. The sweep's black flips
  (280-440) are proven the guest's own empty composite: every write into a flip buffer is a kind 2/3 copy logging 0
  non-black on every 16th row. The cost is the rate: 37.3 flips/s, because the art needs a second 8.3 MB full-target
  copy per flip (<=7 MB of allowance gives 58.4 flips/s and no art, 8 MB gives the art). Next: drop the redundant
  full-target copy, keep the flip #520 digest, and pass 50/s at the same allowance.
- Current stop (bn): the black flip is named and one refusal is gone. Every write this runtime makes into a
  registered flip buffer is a textured quad whose source logs 0 non-black in the boot phase, so the port copies
  exactly what the guest's draw names; a present draw is now never refused by the empty-source gate. Measured in
  the same 26 s sweep: the guest's art starts at flip 440 (was 620), every sampled flip to 680 shows it
  (171,640 or 101,308 distinct colours), and only the boot flips 280-420 are black. 53.7 flips/s, `ctest` 19/19.
  NOT met: three runs at one flip are still not byte-identical (171,640 / no capture / 101,308 colours) and the
  guest's draw count at that flip differs by ~1,200, so the capture point is not one point in the stream. Next:
  dump the differing draws over (1009,0)-(1920,1080) and name the guest's frame clock.
- Current stop (bm): the boot frame is the guest's own art, and the two timing causes behind the black and
  inconsistent frames are named and fixed in one place. A draw that sampled a texture whose decode was still
  running was **refused**, so the pixels depended on a worker thread's progress; it now waits for the decode
  (condition variable, 5000 ms bound) and samples the whole surface. Measured: 14 of 22 flips sampled every 20
  present 171,640 distinct colours (median is art, was black); at flip 520 three runs read 101308 / 171640 /
  101308 colours with two of three PNGs byte-identical. The residual difference is the guest's own wall-clock
  animation stage; 8 of 22 flips still present a black buffer. 53.5 flips/s, `ctest` 19/19. A polling wait
  measured 35.1 flips/s and was replaced. Next: list the flips that present a black buffer and follow the
  buffer's writers.
- Current stop (bl): the frame path's worst submission is named and cut. It is **composition on the
  submitting thread**, not a decode: 181.8 of 182.3 ms inside `compose_try()`, 180.8 ms of it CPU, over
  124 drawn quads at 1.5 ms each, with 0.0 ms of atlas decode. The guest submits the same full-target
  1920x1080 copy dozens of times in a row (`P2_GPU_DRAW_CENSUS=16000`: draws #16027..#16069 identical);
  a repeated copy is now skipped (16,896 of 18,117 in a 24 s run) and every full-target quad is written
  as rows instead of through the per-pixel loop (13 such draws left in 52,000). Three consecutive 24 s
  probes: **54.6, 54.7, 54.5 flips/s**, 0 unresolvable, 352 exports, exit 0, `ctest` 19/19; the same
  probes before the change read 50.9-52.8. The median frame is still black and the presented frame is
  not deterministic across runs (the same guest draw captured black in one run, 512 colours in another),
  so no picture claim is made. Next: log the (source, target) pair of every copy in the heaviest
  submission; 125 distinct 8.3 MB copies remain.
- The game's own entry point runs, the runtime serves **347 exports**, the guest
  reads its asset bundle, opens its RakNet socket and presents at about 50 flips/s.
  Measured in (pp): 49.1 flips/s, 6 of 6 captured frames coloured, 1,745 colours, 51.7 % lit, 143,337 draws over
  2,950 submissions of 35-48 draws, exit 0, `ctest` 18/18.
- With `P2_GPU_COMPOSE_OFFSCREEN=1` the composite reaches a flip buffer: 6 of 6 captured frames coloured,
  1,745 colours, 51.7 % lit, 49.1 flips/s, against the reference's 1,361 median colours and 100 % lit. On the
  default path 0 frames reach a flip and the flip samples an empty surface.
- Current stop (bk): the atlas decode has left the presenting frame. `compose_atlas_prepare()` started a
  worker thread that decodes the surface in 1/64 row chunks and publishes it with a release store; a draw
  that samples a texture still being decoded is refused, so no frame ever samples a half-decoded surface.
  Measured, 24 s: the guest's 4096x4096 BC3 atlas decodes in **171.4 ms on a worker thread**, checksum
  `0x7cfe5bb0296a0d79` (byte for byte the (bj) value, 173,784 non-black samples), and the longest
  submission is **180.7 ms** against **245.7 ms** when the same decode is put back on the presenting thread
  (`P2_GPU_ATLAS_THREAD=0 P2_GPU_ATLAS_SLICE_MS=1000`, which prints `154.0 ms`). `scripts/headless_probe.sh
  --seconds 24`: exit 0, 51.6 flips/s, 0 unresolvable, 352 exports. At flip 520, 2 of 3 captured frames are
  coloured (1,745 colours, 51.7 % lit); at flip 500 the capture falls inside the decode and is black, which
  is the trade this pass records. The frame path's largest cost is now that 180.7 ms submission (#673); the
  three longest (#673, #569, #620) are all in the 173-181 ms class and none is a decode.
- Current stop (bj): the frame path's own stall is measured and reduced. The guest's 4096x4096 BC3 atlas
  was decoded on the presenting frame in **688.2 ms** (the decoder rebuilt the block's two palettes for
  each of its sixteen texels); it is **137.9 ms** now, byte for byte the same output (checksum
  `0x7cfe5bb0296a0d79`, 173,784 non-black samples both ways). With that, **1 of 3** captured frames at
  flip 500 is coloured (1,745 colours) in two consecutive runs, where the build before it captured none;
  the median presented frame is still black. `scripts/headless_probe.sh --seconds 20`: exit 0,
  52.8 flips/s, 0 unresolvable, 352 exports. 137.9 ms is still eight frames of stall, so the decode has
  to move off the presenting frame.
- Current stop (bi): the `+0x98` subsystem is **constructed and never started**. Its router states are
  registered by `0x403467e0`, whose only caller is `0x40346550` — vtable `0x40c36800` slot `0x58`, the
  base class's method — while the `+0x98` class overrides slot `0x58` with `0x40349150`. Both are measured
  **0 hits** with the repaired fetch counter (which now accepts the biased address form, the reason five
  functions used to read as "not measurable"), and `P2_SCAN_FN` finds no live pointer to `0x403467e0`. So
  `0x408072d0` is never entered from that subsystem, `0x40347640` and `0x40178c30` never run and
  `[app+0x6ee]` stays 0. A stuck router would still execute `0x403470cd`; it does not.
- Current stop (bh): `[controller+0x90]` is `MainMenuStateController` (vt `0x40c2f8f0`), attached but
  never updated (slots `0x58`/`0x60`/`0x88` = 0 hits). The state table of `0x403000a0` (jump table
  `0x40300220`) has 8 states, state 4 = the screen push (`0x4030015c` -> `0x4034aae0`). The loading
  bootstrap is state `0x40347640` of the `+0x98` subsystem's router; it calls the loading starter
  `0x40178c30`, and breakpoints on it and on the pump `0x402f5be0` never fire, so `[app+0x6ee]` stays 0.
- Current stop (bf): the frame chain is `GameApp` slot `0x58` -> `0x404ae060` -> `0x404b3600`
  (`SexyAppBase::UpdateFrames`) -> `0x405d78c0` (`WidgetManager::UpdateFrame`) -> slot `0xc0`
  `0x405d5e00` (`UpdateAll`), which walks `[wm+0x10]` and calls `widget->vt[0xc0]`. `UpdateAll` runs
  every frame (400 hits/15 s) but no screen is in the list (both screen slot-`0xc0` functions measured
  0 calls), so no screen update runs; the drive `0x402ffb40` also needs a non-empty pending screen name
  at `manager+0x118`.
- Current stop (be): there is no separate low-loaded module (`0x19b141` = `0x4019b141`, inside
  `load0`; it is `main`). `main` builds `GameApp` (vt `0x40c1ebb0`), which starts the `MainController`
  (stored at `+0xa98`) once. The controller's message entry `0x402fb300` dispatches by type: `1` =
  widget-update tick (`0x402ff380`), `5`/`4` = start-time control messages from `0x40303ae0`. Only the
  control messages are sent, so the tick chain, the controller state machine `0x402f9190` and the
  `+0x48 = 3` writer `0x402f95f0` never run.
- Current stop (bd): the manager is the `MainController` itself (its pump/drive/transition run with
  `rdi` on vt `0x40c2fd70`), and the measured frame path `0x4039e800` calls slot `0x60` of
  `[app+0x10]` = `Sexy::OrbisGraphicsDriver` (vt `0x40c3a9d0`), not the controller. Slot `0x60` of the
  `MainController` (`0x402fb020`) has no caller inside the loadable image, so the dispatch lives in the
  low-loaded module (boot path `0x19b141`/`0x364510`) that `out/disasm/` does not cover yet.
- Current stop (bc): the frame pump runs (~330 Hz, measured from import counts), so the logic layer is
  alive. The front end is message-driven: `MainController` (vt `0x40c2fd70`) is a listener in
  `[app+0x118]`, and its slot `0x68` callback `0x402fb300` runs once per `sceUserServiceGetEvent` event.
  One `Login` event is raised, so two messages (5, 4) arrive; neither is a screen request, so the push
  path `0x403353d0` (request at `[controller+0x90]`, gate `app->[0xae1]` + `app->[0xad8]->vt[0xf0]` in
  {0,6}) never fires and the step runner slot `0x60` `0x402fb020` is never dispatched. The screen
  factory is `0x402f8c30(manager, msgType)`.
- Current stop (bb): `MainController` (vt `0x40c2fd70`) is named by `P2_VTNAME` and its vtable is
  dumped: slot `0x18` = one-shot start latch `0x4033e6c0`, slot `0x58` = start `0x402fa700`, slot `0x60`
  = per-frame update `0x402fb020` (reads app state `+0x220` and dispatches the state handler). Measured:
  the update slot is **never called** (0 hits in 15 s), the flow runner and state machine run once, and
  the engine's NP poll keeps running. That is why `+0x48` never becomes 3 and the screen is never
  pushed.
- Current stop (ba): the app task is started once and never stepped again. `0x4033e6c0` latches
  `+0x18 = 1` around `call vt[0x58]` (the flow `0x402faa30` -> body `0x403000a0`); measured in 20 s,
  `0x4033e6b0` hit once, `0x402faa30` hit once, `0x403000a0` hit once. One app-flow run means one
  controller sub-state-machine run, so `+0x48 = 3` never happens, app state 4 never pushes the screen,
  `controller+0x20` stays 0 and `0x402f7be0` is never called. The four (az) "enqueue sites" are four
  separate flows, not one queue.
- Current stop (az): the front-end controller's sub-state machine is the tail of its message handler
  (`0x402f7130` -> `0x402f7330`..`0x402f7702`), so `+0x48` moves only when a UI message is delivered.
  Measured: one message (`msg.type=5`) in 25-30 s. With it the controller advanced once
  (`0x2f73d5` hit once with `rbx20=3`, `0x2f7441` once) to internal state 3 and stays there; the only
  writer of `+0x48 = 3` (`0x402f7426`) never runs, so app state 2 stays at 2 and app state 4 (the
  screen push `0x4034aae0(switch->[0x98], name)`) is never entered.
- Current stop (ay): the front-end screen is pushed by the app's own state machine at **app state 4**
  (`0x4034aae0(switch->[0x98], name)`, body `0x4030015c`), which state 2 enters only when
  `MainMenuStateController+0x48 == 3`. The measured controller internal state (`controller+0x6c`, from
  `[node+0x20]` of the list at `controller+0x58`) is **3** in all 94 samples, so its case 3 runs the
  profile job every frame and `+0x48` cycles 5 -> 0 -> 1 -> 4; `+0x48 = 3` is only ever written at
  `0x402f7426` (internal state 1). The screen slot `controller+0x20` stays 0 and the only builder
  `0x402f7be0` (three call sites, all error branches) got zero hits.
- Current stop (ax): the port signs in, so a plain run reaches state 2 through the guest's own
  registration (`[hle] ... delivers state 2`, `[prof] bc=2 c5=1 gate=1`), but the front end is still
  not installed: the object exists (`[swst] sw+0x90 vt=0x40c2f8f0`) and `module+0x30` stays 0
  because the install path is the message handler `0x402f7130`'s type-1 dispatch
  (`0x402f71a3` -> `0x402f7810`) and no type-1 message carried a front-end screen. `0x402f7be0` is
  the `Store_Timeout` screen and `+0x48 == 5` is the error-screen chooser, so bit 0 set means "no
  error screen", not a wait.
- Current stop (av): the front-end creation body returns early because `OrbisProfileData+0xbc` is 0,
  and that field is set by the NP state the runtime delivers: `sceNpCheckCallback` calls the guest's
  callback `0x4039de50` (registered at `0x4039dbf7`), which forwards `(userId, state)` to the per-user
  apply `0x403aef20`; only state 2 (SignedIn) stores `+0xbc = 2`. The port delivers SignedOut. With
  `P2_NP_STATE=2` the gate opens (breakpoint `0x2f7dd1` hit) and the parent then waits on
  `OrbisProfileData vt[0xc0]` in its `+0x48` cycle without calling the screen allocation `0x402f7be0`;
  that slot is `[+0xb0] & 1`, measured `+0xb0 = 0xd`, and the bit is set at `0x403b154a` (do).
- Current stop (do): the front-end screen is never selected because no profile is marked active. The
  creation body `0x402f7d80` runs (from `0x402f7444`) and returns at `0x402f7ec5`, because
  `GameProfile->vt[0x88]` -> `OrbisProfileData vt[0x48]` (`return [+0xbc] == 2`) is false. `+0xb8 = 2`
  proves the `PROFILE`/`DATA` load succeeded, a write watch over `prof+0xb0..+0xe0` sees no store at
  `+0xbc`, and the only `+0xbc = 2` store (`0x403af06b`) sits in the per-user apply `0x403aef20`, which
  the guest calls once with user 1, mode 1.
- Current stop (ag): the attach chain runs - switch `call *0x30` at `0x402fa856` -> base init
  `0x4033e5d0` -> parent slot `0x48` `0x402f7cb0` (measured executing with the parent as `rdi`) ->
  controller slot `0x30` - and stops because the controller's slot `0x48` (`0x40802070`) is a bare `ret`.
  Its `+0x10` is set to the app, `+0x18` stays 0, and only slot `0x18` (`0x402f61a0`) would set it.
- Measured in (ng): the atlas draws are full-screen quads in the guest's own vertex data
  (`(0,0)` to `(1920,1080)`, UV `0..1`), the viewport registers read 0 at those draws, and
  the pixel user data holds no rectangle. The port draws what the guest submitted, so the
  sprite rectangle must come from the vertex program's own constants.
- Measured in (ni): the pad works and the guest polls it (855 reads in 25 s); a held Cross reaches the
  guest and changes the frame in 1,159,592 of 2,073,600 pixels. The overlay draws are batched strips of
  6 and 12 vertices; drawing all their quads made the picture worse, so one quad per draw stays.
- Measured in (ng): the audio path is clean. A 60 s ALSA run wrote 59.973 s of audio with
  0 underruns and 0 failed writes, and the captured stream has no gap after its 21.4 s
  lead-in, so the choppiness heard on the host is not an underrun.
- Measured in (nh): the vertex program's only constant is the projection. Its user data
  holds the two attribute-table pointers and one descriptor (`0x7a005c4`, 4 records), and
  the dumped program loads that matrix and multiplies the position by it. The quad
  rectangles over 40 s are 70 at `(0,0)-(1,1)`, 47 at `(0,0)-(1920,1080)` and 1 at
  `(0,0)-(14400,4556)`, so the guest's frame is the atlas page drawn and copied full-target.
- Measured in (nj): the overlay draws are triangle fans (`VGT_PRIMITIVE_TYPE` `0x4`) of 6 and 12
  vertices, and the guest's scissor is now applied, so the whole fan and the four-vertex clamp give
  the same picture (1,745 colours, 51.7 % lit). The clamp stays: 50.1 flips/s against 44.1.
- Measured in (nk): the guest writes **58** context registers and one VGT uconfig register
  (`0x242` = `6`); `0x202` (`CB_COLOR_CONTROL`) is never written, so the (nj) "mode 0 = colour
  disabled" reading was a never-written register. The viewport is written per draw at
  `0x10F..0x112` (`960 960 -540 540` for full-screen, `128 128 -128 128` for 256-pixel offscreen
  passes), but the port read `0x210F..0x2112` (never written) and always used its fallback. That is
  fixed; the presented frame is byte-identical, because the atlas draws already program `960`.
- Measured in (nk): the atlas draws carry 6 vertices `(0,0),(1920,0),(0,1080),(1920,1080)` plus two
  degenerate `z=0.5` ones, UV slot 1 = `0..1`, colour slot `(0,0,0,1)`, V# bases `0x1fb9f8000` and
  `0x1fa3f0000` repeating unchanged, and a pixel program that samples `attr1` and multiplies by
  `1 1 1 1`. No sub-rect exists in the state the port reads, so no UV remap was invented.
- Next measurement (nk): run the same dump under the vendored shadPS4 soft-Vulkan path
  (`tools/shadps4-softvk.patch`) and diff its per-draw log against this one to name the draws or
  packets the port never executes.
- The Vulkan route (`gpu/`) is the only 60 fps path: the software composer is measured at 57-62 % of its
  own per-pixel ceiling and cannot meet 16.6 ms at the title's 37M px/frame (oi, B70). `gpu/` renders a real
  indexed draw on the host's Vulkan device (oj, B71): both SPIR-V modules validate, a pipeline with vertex
  input exists, and `vkCmdDrawIndexed` reads back an interpolated-colour quad. Since (ok) a synthetic GNM
  stream (`SET_RESOURCES` + `DRAW_INDEX_AUTO`) through `p2_gpu_submit` draws a texture-bound quad, with
  the bound resource changing the readback colour. Since (ol) the submission socket is real: every
  resolved DCB/CCB the guest names in `sceGnmSubmitCommandBuffers` / `sceGnmSubmitAndFlipCommandBuffers`
  is decoded by the backend (opt-in `P2_GPU_BACKEND=1`), the PM4 header is the guest's own encoding,
  and the V# at SH 0x54 and T# at SH 0x10/SET_RESOURCES use the GCN descriptor layouts. The GCN
  translator and fetch tables are still missing, so the bootstrap vertex payload remains a stand-in.

## M0 — Scaffold — done

Layout, build, docs, dump inspection, image preparation, loader, unit tests.

Exit (met): `cmake --build build` and `ctest` are green; `p2probe CUSA00743`
reports a usable dump; `scripts/prepare.py` writes `work/game_image.bin` and
records the `image_base` that [GAME_FILES.md](GAME_FILES.md) documents.

## M1 — Boot to the entry point — done

Map the image, install a module table and jump. The first objective is not a
frame: it is reaching the game's own `main` and naming the first import it
cannot resolve.

Exit (met): the entry runs its constructor chain and calls `main` at guest
`0x19b100`; a stop inside guest code is reported with its address and, when
there is one, its import NID. Evidence: [BOOTLOG.md](BOOTLOG.md).

Landed: container layout from the SELF entry table (`image_base = 0x67f0`),
biased load with all 25,596 relocations applied, import stubs and GOT slots
routed to a dispatcher that names them by library and NID, the reference entry
contract (params block, exit callback, 8 MiB guest stack, FS = guest TCB), the
seccomp syscall trap and guest-address fault reporting.

## M2 — Runtime spine — done (ay)

`libc`, `libSceFios2` serving `/app0`, `libScePosix`, `libSceRtc`,
`libSceUserService`, `libSceSystemService`, `libSceSysmodule`, threads and
synchronisation.

Exit (met): the game opens and reads `/app0/game_data/main.rsb` end to end,
loads its resource groups with its own decompression threads, and reaches the
display setup. The "blocks in `libSceVideoOut`" clause of the original
criterion was superseded when the display came up in (x).

State: 342 exports implemented, 6 calls answered 0, all of them HTTP, SSL, NP or
platform entry points that belong to M5/M6 ([MODULES.md](MODULES.md)). The
runtime is plain C; the only C++ translation unit is the guest exception
forwarder.

## M3 — GPU: first frame — in progress (100)

`gpu/`: command processor, GCN decode, shader translation, textures, presenter,
plus `libSceVideoOut`, `libSceGnm`, `libSceGnmDriver`, `libSceGpuAddress` and
`libSceShaderBinary`.

Exit (not met): the PopCap logo animation renders at a stable frame rate with no
Vulkan validation errors, and a frame capture shows the expected geometry. The
phase must also hold the project floor: **60 fps at 1080p** on the floor
hardware (Vulkan 1.2, 6 GB VRAM, 5 GB RAM), with **every shader compiled before
the loading screen ends** and no presented frame creating a pipeline.

State (ij): the duplicate is fixed at its source. `quad_exec_one()` overwrote the draw's own vertex colour
with the pixel program's `1 1 1 1`, so the engine's echo draws - every glyph and title cell has one - painted
opaque. `p2_vertex_colour_wins()` (`libgnmdriver.c:7286`, pinned by `tests/test_vert_colour.c`) keeps the
guest's colour except for the head scaffold's opaque black. Same tree, same settings: lit flips **5 of 8 ->
8 of 8**, median colours **112 -> 1,367** against the reference's 1,361 (best 1,442 vs 1,449), ratio **0.996**.
What remains is the intro's own assembly state and soft ray bands across the logo.

State (ii): the attribute fetch is proven correct, not misread. One 32-byte record holds the position at
+0x00, the vertex colour at +0x10 (`ff ff ff ff`, white) and the UV at +0x18, and the three V# bases are field
offsets into it (`p2_vsharp_decode()`, `libgnmdriver.c:2885`, pinned by `tests/test_vsharp.c`). The (ih) premise
that the colour slot read the position's bytes is withdrawn. `p2_program_tint()` no longer caches on the program
pointer alone (`:7193`), but both front-end programs still yield `1 1 1 1` because their user block is zero, so
**no pixel changed and the duplicate remains**; the next step is the program's export path, not its operands.

State (ig): the composite ping-pong copies are named with data. `[uvrec]` shows their own four-record window holds
**no UV attribute** (`slot -1`) while their vertex count is `3221321984`, the next packet's header, so the UV rect the
route reported (`(0,0)-(0.9919,0.6101)`) was read from 32 records of the following draws. `quad_exec()` painted the
buffer head's full-target scaffold for them, i.e. geometry the guest never wrote. They are now executed as the 1:1
carry the guest asked for (`[owncopy]`, `libgnmdriver.c:10791/10803`, `P2_GPU_OWNCOPY=0` for an A/B). `CB_COLOR0_INFO`
`FAST_CLEAR` (bit 13) is 0 on every target and the clear words are never written, so no hardware clear is involved;
dropping the copies leaves a white frame, so they carry the frame and must run. Lit-frame colours move 1,163 -> **1,336**
against the reference's best 1,449, and **the pale duplicate logo and the ray wedges remain** - the next pass starts at
one atlas cell drawn three or four times per flip at drifting quads.

State (fl): the shared full-target quad those draws read is written by the guest's own `memcpy` during the run, so the
geometry decode is faithful; what remains is that the page draw samples a 2048x2048 texture that no draw in the whole
run renders into. The picture is still the page, not the title screen.

State (fe): a draw whose constants window holds the stream's own words no longer collapses - the transform is
followed through the descriptor the window carries - but the picture that reaches the screen is unchanged: the
atlas page still covers it.

State (fd): the pixel program reads one image plus its sampler, so the composition's single texture matches the
guest's program, and the screen carries a 1:1 copy of the composed surface. The remaining fault is the port's own:
the same draw is prepared at two sites, and the second one puts every corner on x = 960.

State (fc): the geometry is no longer in doubt - the guest's own attributes carry the full-target quad and its
UV rect - and the frame after the load is the atlas page because the composition applies one of the three
resource groups the page draw names.

State (fb): the program's constant window is named by the reference's SBASE rule and equals the window the port
draws with, so the matrix path and the shader agree; the page draws are the guest's own command with the right
projection, and a UI draw's window bytes are what the guest submitted (unchanged at the six draws after #1686).
The frame is unchanged and its capture median is still set by host load (best 2,332, median 1 at load 5.76).
57.6 flips/s.

State (fa): the draw's constant data is read, not guessed, and it holds no sprite rectangle. The composite
window is the pixel-to-NDC 4x4; a UI draw's window of the same descriptor shape is a table that names the same
4x4 one level down, which is why the port transforms those draws by the wrong bytes and they write no pixel.
Following that table was measured and reverted, and the frame could not be graded this pass because the host
was loaded (28 of 121 frames coloured, best 2,332, median 1). 58.4 flips/s.

State (cy): the draws that build the composite are executed instead of refused: the zero-viewport test compared the
"0x10F was written" flag against values read from the 0x210F window, so every draw whose 0x10F words are a buffer
descriptor was dropped; 0 refusals now (was 6+ in 20 s) and 140 of 221 dumped frames carry colour. The picture is
still the 4096 atlas page, because each draw reads record 0 of its V#. 58.1 flips/s in a 20 s run.

State (bu): the full-target replay is a byte table per recorded tint (5.0 ms, was 13.7 ms, 0 differing bytes
checked), a draw the guest's own viewport or scissor removes is executed by no path, and the guest's own
composite command is measured to be the whole atlas sheet over the whole target.

State (bs): every 20 s sample is at or above 50 flips/s, and the frame is still byte-identical.

State (br): composition is 1.9 ms per flip (the 182.6 ms blit spike is gone) and the frame is still byte-identical;
the flip rate of 48-51/s is now set by the guest's own frame and host scheduling.

State (bq): the present copy no longer runs (the flip reads its source) and the frame stays byte-identical; the
rate is 48-50 flips/s with a measured ceiling of 57.6 flips/s when composition is off.

State (bp): the copy trace is in and the frame path is faster but still short of 50 flips/s; the two 8.3 MB
copies per flip are load-bearing and cost 6 ms of a 21 ms frame.

State (bo): the presented frame at a given flip is byte-identical over three runs under a gate that depends only
on the guest's stream; the remaining black flips are the guest's own empty composite. The rate is 37.3 flips/s and
the two full-target copies per flip are what it costs.

State (bn): a present draw is never refused, and the black flip is proven to be a faithful copy of a black
source (every flip-buffer write is a textured quad logging 0 non-black). The guest's art now starts at flip 440
instead of 620 and no sampled flip after it is black. Byte-identical runs are not achieved: at one flip index the
guest's own draw count differs by ~1,200.

State (bm): the boot frame now carries the guest's own art because a draw that samples an undecoded texture
waits for it instead of being refused; 14 of 22 sampled flips present 171,640 distinct colours and the median
captured frame is art, where (bl) recorded black. Two of three runs at flip 520 are byte-identical; the third
differs by the guest's own animation stage. 8 of 22 flips still present a black buffer, and that is the next
measurement. 53.5 flips/s.

State (bl): the composition path's cost is attributed and reduced. The worst submission is 182.3 ms and
181.8 ms of it is `compose_try()` on the submitting thread (180.8 ms of CPU, 1.5 ms per drawn quad,
0.0 ms of atlas decode), so the (bk) question "what does the 180.7 ms submission spend" is answered:
the composition, not the decode. Full-target quads take a row path (the per-pixel barycentric loop runs
on 13 draws in 52,000 now), a copy that repeats the previous draw's source and target is skipped
(16,896 of 18,117), and a target whose pitch is its row width is one `memcpy`. 54.5-54.7 flips/s in
three consecutive 24 s probes, against 50.9-52.8 before. The frame is not deterministic across runs and
the median frame is still black, so the gate stays unmet.

State (bj): the composition's own BC3 atlas decode was a 688.2 ms stall inside a presented frame and is
137.9 ms now, with identical output; one captured frame in three is coloured, the median frame is black.
The runtime decodes the guest's command buffers and presents the buffer the guest names, and the
presented frame is now the guest's own art. Three faults
stood between the composite and the flip buffer and each was measured in (nf): the
compose time budget refused every draw whose target is a registered flip buffer
(199,923 of 200,000 draws skipped, 0 writes into the flip buffers); the 10-format
sampler re-decoded the whole 8.3 MB source surface for every copy (9.3 flips/s); and
the offscreen write path took its row stride from the source's width, so a 4096-wide
atlas drew diagonal bands into the 1920-wide composite. The atlas decode uses the PS4
tile order now — a row-major grid of 8x8-block tiles in Morton order, read from
peggle2-nx's `lib/conv/ptx.js` — and the guest's 16 MB atlas decodes to the title
screen's own art. Measured: 4 of 4 captured frames coloured, 1,745 colours, 51.7 % lit,
50.1 flips/s. The gap is placement: each sprite is drawn at its atlas position instead
of its screen position, the background fill is black, and a white region covers the
lower right. No Vulkan draw runs and `gpu/` is not linked into `p2boot`.

State (gz): the rows of glyphs inside every sprite are not a sampling defect in the glyph draws - those
sample one cell each (13x19 px quad, 13x19 texels) - but **42 full-target draws per flip that sample the
whole 2048x2048 font page with UV 0..1**, each reading the buffer head because its own
`VGT_INDX_OFFSET` window holds another draw's 2x2 px patch with no UV rectangle. The page's own art draw
reads the same head for the same reason, so dropping or narrowing that fallback empties the page
(measured: 0 non-black against 2,066,357). The rectangle is in neither the draw's constant buffer (all
zeros) nor its VS user block (identical across draws), so the open item is the state that makes
`VGT_INDX_OFFSET` belong to the draw - see MODULES "the sprite rectangle is not in the draw state the
port reads (ng)".

State (ha): **the atlas-sheet picture is gone.** The rows of glyphs were not a sampling defect and not
the font page either: the 42 full-target draws per flip that painted them contain no `IMAGE_SAMPLE`, so
their SH 0x10 descriptor is another draw's font page. `compose_source()` now tests the program's own
instruction list and refuses a draw whose program samples nothing. A/B at the same window: 2,066,357
non-black with the bands against 2,018,645 presenting the title screen's own art (logo, "2", rainbow
sphere, clouds, sunburst rays, PLAY bar, copyright line), both viewed. The frame still has black wedges
where the refused draws wrote, the logo sits small and off-centre against the reference, and the PLAY
button has no focus state, so Gate 3 stays unmet. Next: a row-fill path for an untextured full-target
draw so those wedges close without the per-pixel fill cost (measured 15 flips in 45 s).

State (hb): **the no-sample family renders instead of being dropped, and its geometry is its own window.**
The family is mixed, not 42 identical stretches: `[compose] draw #17940: window 436 quad yes
(0.0,0.0)-(1920.0,1080.0) colour yes (1.00,1.00,1.00,0.98)` is the page's full-target fill, `#17941`/
`#17942` are 16x33 and 17x35 sprite pieces at their own places, and `#17943`/`#17944` are 0x2 and 0x0
pixel quads. `compose_try_inner()` now sends a draw whose pixel program samples no image and whose
descriptor is a texture to the fill path, painted by `quad_exec_one(..., quad_first_vertex(), nverts)`
with the draw's own colour; the row store loop (`p2_fill_row()`) makes a full-target fill cheap.
The head fallback is disproved with numbers: a fill of it presented four cleared frames at 0 non-black
pixels, against 2.02-2.03 M with the own window. Refusals fall from 400+ per run (print cap) to 0 and the frame
keeps the title art, but the black wedges do not close: the family's own fills land in `0x01f9bf80`
and the presented frame does not change (2.17-2.49 % black against the baseline's 2.29 % / 2.44 %).
Next: a draw census on the art flip to find the backdrop behind the sunburst rays.

State (lg): **the capture is open and the frame is measured at colour ratio 0.975.** `P2_FRAME_DUMP`
wrote nothing because its gate read `p2_gpu_present_composed()`, a flag the title's route never sets;
with the gate removed from the read path, 40 frames of a 75 s run come out at a median 1,328 colours and
100.0 % lit against the reference's 1,362, 39 of the 40 at 0.00 % pure black. The title, the wordmark,
the rainbow sphere, the sunburst, the clouds, the PLAY pill and the copyright line are all present and
viewed. The measured fidelity gap is now the glyph runs: every run loses its first cell (`LAY`,
`LECTRONIC`, `RTS`, `NC.` against the reference's `PLAY`, `ELECTRONIC`, `ARTS`, `INC.`), which (jb)'s
"the guest submits three quads" reading does not explain across four runs in one frame. Next: trace one
glyph run's own-window draws and find the draw the first cell is missing from.

## M4 — Input and audio — in progress (70)

`libSceAudioOut`, `libSceAjm` (ATRAC9), `libScePad` over the host keyboard and
gamepads, menus and one level playable end to end.

Exit (not met): start a game from the menu, finish a level, with sound and a
gamepad.

Measured (pb): the single title/attract Cross press completes synchronously inside the guest's
keydown stack (`0x403024f0 -> 0x402e4770 -> 0x402e4960 -> 0x402e3180 -> 0x403630d0`, no HLE wait
or pump on that path), then the app installs the menu screen and `0x402f6990` builds its six
adapters, so `screen+0x48` remains 0 until a second press. Post-press frames differ from the
title (blue PLAY pill gone), so one press does advance the picture. The pad's connected flag
now combines keyboard, gamepad and scripted sources (`libpad.c:238`). Gate 3 remains not met.

Measured (pa): the title/attract Cross press enters the menu screen (switch state 0 -> 1 -> 2, six jobs
built by `0x402f6990`, scene and profile valid); the ring's ready bytes are those jobs' click flags and a
second press sets the active item 3 flag, runs `0x402f7d80` and writes `screen+0x48` 4, 5, 0, 1. The
state-2 wait model was corrected to accept results 1, 2, 3, 6, 7. A single press still cannot click the
item it creates; Gate 3 remains not met.

Measured (pc): the single title Cross press reaches the menu and the settled frame at flip 1183
(`work/logs/pc29.log`, `/tmp/pc29post/frame-0003.png`) draws the full item/badge/pill set (B63 still
drops each uppercase run's first letter). The renderer now decodes `CB_BLEND0_CONTROL` factors/ops
(`gpu/blend_state.hpp:43-63`, `gpu/renderer.cpp:15-53,1116-1129`) so additive glows render correctly.
With the selection moved by D-pad Up, a later Cross press enters switch state 3
(`state(0x220)=3 ... +0x48=2`, `b0=21SingleplayerModeState`, `b0+0x118=0x9`, target
`StoreStateController`) and then stays on a white transition while the Singleplayer loader waits
(`work/logs/pc26.log:3009,3041`; `pc27.log:2925`); Gate 3 remains not met.

Measured (kk): input cannot reach the title screen yet, and the reason is the guest, not the
library. A scripted press is read 2 times while the game loads (`P2_PAD_SCRIPT="3000:4000,3400:0"`,
216 reads) and not at all after the front end is up (6500/7500/9500/12000 ms steps: 0 button-mask
changes), because the guest's calls to `scePadReadState` nearly stop when the front-end screen
appears. The engine's own mapping sends Cross to key 6 and Circle to key 7 while its input
manager's `+0x2c0` byte is zero, so Cross is cancel in this build. The next measurement is the
caller of the pad poll at `guest 0x5efc2d` and what stops it.

State: audio is real. The guest's ATRAC9 payloads decode (163,842 frames in a
150 s gated run, (er)), and the mixed output reaches an opened ALSA device with
0 underruns and a clean drain (lb). `libScePad` implements all eight imported
exports with the `OrbisPadData` layout pinned by a unit test
([MODULES.md](MODULES.md)). The criterion stays open because the guest never
calls `scePadOpen`: it stops in the front end before a menu exists, and input
latency cannot be measured until a real pad read is on the frame path. That stop is the normal
route and not a fallback (ah): the app's state-1 branch returns 2 because the
`MultiplayerModeStateModel` record reads 0, and the only screen the screen manager ever installs
and activates is the intro video. The front-end screen's creation body also returns early, because no
profile is marked active: `OrbisProfileData+0xbc` stays 0 unless the runtime delivers NP state 2 (av).

Measured (js): a Cross press now moves the front end. The press starts the
`GetNetworkPrivlegesThread` body `0x403b0ea0`, its call `0x403b1470` answers
`sceNpCheckNpAvailability` and `0x403b154a` stores `OrbisProfileData+0xb0` bit 0 (4/4 hits), the App
pump `0x40014030` runs (4 hits), and the screen switch moves `state(0x220) 0 -> 1 -> 2`, reaches 5 and
falls back to 2. The exit criterion stays unmet: no menu is installed and no pad is opened.

## M5 — Saves, dialogs, content — in progress (15)

`libSceSaveData` and the save-data dialog writing PS4-format saves,
`libSceAppContent` for the five add-ons in `Game/DLC/`, the launcher (game folder,
settings, controllers) and the `user/` layout.

Exit (not met): progress survives a restart, and an add-on's content is visible
in the game.

State: `libSceAppContent` is real (ks). It answers the SKU flag, reads
`USER_DEFINED_PARAM_1..4` from the application's `sce_sys/param.sfo`, and
enumerates `<parent of the game folder>/DLC/<title id>/<label>/sce_sys/param.sfo`
with the reference's count-query and `hit_num` semantics: five entries in this
dump, each reported Installed. The common and save-data dialogs are modelled as
polled state machines (ko). `libSceSaveData` implements the three exports the app's own save-data
check calls - initialize, an empty directory search, terminate ((ga), `docs/MODULES.md`) - so that
check now gets a result instead of a bare 0; the mount, read and write side, the dialog's file side,
the launcher and the `user/` layout are still planned. The title transition is measured to wait on
the engine's save-data dialog, which no reached code opens ((ga)). (pd) adds `libSceMsgDialog` as a
polled system/user dialog state machine with a modal RGBA system panel drawn over the guest's
presented frame (`src/runtime/modules/libmsgdialog.c`, `libvideoout.c:4482`), guest-verified on the
STORE `TRC_EMPTY_STORE` dialog (`work/logs/pd_store.log:2948,2960`).

## M6 — Network, trophies, packaging — in progress (35)

`libSceNpTrophy`, `libSceNet` and `libSceNetCtl` for RakNet, graceful failure for
`libSceNp*`, packaging (AppImage and folder zip) and a performance pass.

Exit (not met): a build a new user can install and play without reading this
repository.

State: the socket layer is real (mn). `libSceNet`'s sixteen imports and the ten
`libScePosix` socket entries are served against host sockets, with the guest's
descriptor table shared by files and sockets, and `libSceNetCtlGetInfo` reads this
machine's link state. The engine's RakNet socket is created, configured and bound;
the receive loop has not started yet. `libSceNpTrophy` and packaging are not
started, and the 5 calls still answered 0 (Remoteplay, Ssl, Http,
NpMatching2, VoiceQoS) are this phase's next work. (pd) ports `libSceNpWebApi`
(11 imports, real context/request lifecycle with honest offline
`NOT_SIGNED_IN 0x80552907`) and `libSceNpCommerce` (7 imports), guest-verified
on the STORE offline error path (`work/logs/pd_store.log:2946-2948`); the real
PSN catalog needs a signed-in session and is not faked.

## Non-goals

- macOS and ARM64 (that is PS4Recomp's problem), and therefore an
  x86-64 to ARM64 translator of this project's own.
- Upscaling (FSR, DLSS), frame generation, HDR and ultrawide: a 2D title gains
  little and the support surface grows a lot.
- A general PS4 emulator. If Peggle 2 does not call a module, it is out of
  scope, however tempting a generic implementation looks.
- A modding API. Loose-file overrides may come later; a plugin SDK will not.

State (hc): **the blend enable is bit 30 and the wedges are gone.** `P2_GPU_COVER_MAP` proved every
black pixel had executed geometry over it, and the last coverers were the full-target strip draws
(`[census] #18072: cb 0x01f9bf80 <- T# 0x01e61380 4096x4096 dfmt 37 verts 6 prim 4 quad
(0,0)-(1920,1080)`), so the defect was the write decision, not the geometry. `CB_BLEND0_CONTROL`'s
enable is bit 30, not bit 0 (shadPS4 `regs_color.h:44-58`); the front end's `0x40000504` is enable +
`SrcAlpha` + `OneMinusSrcAlpha`, so those draws now blend and the cloud backdrop survives. Black
2.28 % -> 0.00 % (0 pixels) at flip 0340 in two runs, 1,636 colours at 100.0 % lit against the
reference's 1,361 at 100.0 % (ratio 0.610 -> 0.832). Still open: the logo is drawn twice (a ghost copy
at the left) and the white rays paint over it, and the app still installs no screen (fz). Next: order
those layers from the guest's own draw order and write mask.

State (hd): **the repeat exemption is back, licensed on idempotence.** `p2_write_is_idempotent()` says a
second identical blit writes the same bytes only when the write is unblended, or `SrcAlpha` over a fully
opaque source; a partly transparent blended write composites over its own result and is not covered.
`[dedupe]` skips return to **5,500** per run (4,500 in (hb), 0 in (hc)) and the 45 s window presents
408-413 flips against 336-344. Black stays 0.00 %, 1,638 colours at 100.0 % lit, ratio 0.832 -> 0.860.
The doubled logo is measured and **not** shipped: `P2_GPU_COVER_RECT` names its draws (`#15745`,
`#15751`, full-target copies of the composite) and the ghost is in the composite itself, so it is the
atlas page landing twice; fixing it needs the per-sprite UV rectangle (the (ng) blocker), not an order
or repeat decision. fz: still no screen installed.

State (ie): **the page's per-sprite rectangles are confirmed from the guest's own bytes**, and the second
logo is one draw, not a copy. #17159 carries the whole 4096x4096 page (`attr 1 (0,0)-(1,1)`) over the
whole target (`attr 0 (0,0)-(1920,1080)` px); the sampler route executes it, it fills the page, and
skipping it leaves the page flat (`out/ie1`, one distinct colour). So the ghost is what that draw puts on
the frame; the next measurement is the pixel program's own descriptor and the page's height beside the
port's `SH 0x10` word. The coverage probe left the draw path (`cov_active()`), and its report now takes a
copy of the surface as that flip left it in the present path, and it follows the surface word; what is
left of the old 1,555,200/0 pattern is that the map only records draws that reach the pixel loop. Two (gv) runs:


State (if): **the page draw samples the descriptor the guest names.** Its program decodes `sample 1 srsrc 1
ssamp 3 dmask f` and the T# at that window is word-for-word the one at `SH 0x10`, with the base resolving,
so (ie)'s first branch is disproved; the atlas's BC3 alpha decodes as stored (33.55 % of texels at alpha
0). What the page adds is part of the frame's wash and not the pale duplicate of the logo: refusing every
whole-extent `dfmt 37` stretch (`P2_GPU_SKIP_FULLPAGE=1`) drops the small atlas copy and the colour count
from 185,179 to 85,843, and the duplicate stays. The flip's `fill-no-geom` draws are zero-area stems, so
they are not the loss either. Next: name the draw behind the duplicate and the ray wedges from one lit
flip's `[tail]`.428 and 419 flips, `[dedupe]` 6000 and 5500, 0.00 % black on the aligned flips, 1,638 colours at 100.0 %
lit, ratio 0.831. fz: still no screen installed.
