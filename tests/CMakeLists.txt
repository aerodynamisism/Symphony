add_executable(test_loader test_loader.c)
target_link_libraries(test_loader PRIVATE p2core)
p2_warnings(test_loader)
add_test(NAME loader COMMAND test_loader)

# The import boundary: the generated trampoline, the export registry, the heap.
add_executable(test_dispatch test_dispatch.c)
target_link_libraries(test_dispatch PRIVATE p2core)
p2_warnings(test_dispatch)
add_test(NAME dispatch COMMAND test_dispatch)

# The guest-facing formatter at the exact sizes the two 156-character resource
# names need (the registration path formats "<name>|<id>" into 160 bytes).
add_executable(test_format test_format.c)
target_link_libraries(test_format PRIVATE p2core)
p2_warnings(test_format)
add_test(NAME format COMMAND test_format)

# libScePad: the OrbisPadData layout and the keyboard map, at the byte level.
add_executable(test_pad test_pad.c)
target_link_libraries(test_pad PRIVATE p2core)
p2_warnings(test_pad)
add_test(NAME pad COMMAND test_pad)

# libkernel's timed mutex: the timeout is a real deadline, and success means held.
add_executable(test_pthread test_pthread.c)
target_link_libraries(test_pthread PRIVATE p2core)
p2_warnings(test_pthread)
add_test(NAME pthread COMMAND test_pthread)

# The guest's libstdc++ RTTI singletons and libc __dynamic_cast: the served vtables
# are the address points typeid() uses, and a real cast through the export table works.
add_executable(test_rtti test_rtti.cpp)
target_link_libraries(test_rtti PRIVATE p2core)
p2_warnings(test_rtti)
add_test(NAME rtti COMMAND test_rtti)

# The RTTI class-name reader: a vtable, its type_info and the name at [type_info+8], against
# a fake address space so the refusal cases (no type_info, pointer outside the image, a name
# that is not ASCII, a reader that fails) are all exercised.
add_executable(test_pump_gate test_pump_gate.c)
target_link_libraries(test_pump_gate PRIVATE p2core)
p2_warnings(test_pump_gate)
add_test(NAME pump_gate COMMAND test_pump_gate)

# Generic address-precise INT3 probes: the safe one-shot default and bounded repeat-cap parser.
add_executable(test_breakpoint test_breakpoint.c)
target_link_libraries(test_breakpoint PRIVATE p2core)
p2_warnings(test_breakpoint)
add_test(NAME breakpoint COMMAND test_breakpoint)

# The range write watch's single-step state is per thread: two threads faulting on a watched page
# each take back their own step instead of clearing the other's (exit 133, pass pq).
add_executable(test_watch_step test_watch_step.c)
target_link_libraries(test_watch_step PRIVATE p2core)
p2_warnings(test_watch_step)
add_test(NAME watch_step COMMAND test_watch_step)

add_executable(test_front_retry test_front_retry.c)
target_link_libraries(test_front_retry PRIVATE p2core)
p2_warnings(test_front_retry)
add_test(NAME front_retry COMMAND test_front_retry)

add_executable(test_init_meta test_init_meta.c)
target_link_libraries(test_init_meta PRIVATE p2core)
p2_warnings(test_init_meta)
add_test(NAME init_meta COMMAND test_init_meta)

add_executable(test_rela_ref test_rela_ref.c)
target_link_libraries(test_rela_ref PRIVATE p2core)
p2_warnings(test_rela_ref)
add_test(NAME rela_ref COMMAND test_rela_ref)

# ELF64 R_X86_64_64 is S + A. The C++ RTTI vptrs in this image use A = 0x10 (the
# Itanium vtable address point); dropping it made the host __dynamic_cast
# dispatch through the wrong vtable word.
add_executable(test_data_slot_addend test_data_slot_addend.c)
target_link_libraries(test_data_slot_addend PRIVATE p2core)
p2_warnings(test_data_slot_addend)
add_test(NAME data_slot_addend COMMAND test_data_slot_addend)

add_executable(test_classname test_classname.c)
target_link_libraries(test_classname PRIVATE p2core)
p2_warnings(test_classname)
add_test(NAME classname COMMAND test_classname)

# The scripted-input overlay, driven by the step list and the read numbers a real run printed
# (out/logs/gx2.log): the press at 7000 ms, the release, the second press at 12000 ms, and the
# hold rule that keeps a press no read has reported from being lost.
add_executable(test_input_script test_input_script.c)
target_link_libraries(test_input_script PRIVATE p2core)
p2_warnings(test_input_script)
add_test(NAME input_script COMMAND test_input_script)

# libSceSaveDataDialog + libSceCommonDialog: the status model the frame tail polls.
add_executable(test_savedatadialog test_savedatadialog.c)
target_link_libraries(test_savedatadialog PRIVATE p2core)
p2_warnings(test_savedatadialog)
add_test(NAME savedatadialog COMMAND test_savedatadialog)

# libSceSaveData: initialize, the empty directory search the app's own save check makes, and
# terminate returning the service to uninitialized.
add_executable(test_savedata test_savedata.c)
target_link_libraries(test_savedata PRIVATE p2core)
p2_warnings(test_savedata)
add_test(NAME savedata COMMAND test_savedata)

# libSceNpManager's callback pump (register once, deliver once from the check poll,
# signed-out answers without a PSN session) and libSceAppContent's add-on inventory,
# read from a temporary DLC tree this test builds itself.
add_executable(test_np test_np.c)
target_link_libraries(test_np PRIVATE p2core)
p2_warnings(test_np)
add_test(NAME np COMMAND test_np)

# The live-reference scan (P2_SCAN_FN): whole-word matching, the hit cap, and unreadable addresses.
add_executable(test_scan test_scan.c)
target_link_libraries(test_scan PRIVATE p2core)
p2_warnings(test_scan)
add_test(NAME scan COMMAND test_scan)

# libSceAudioOut port lifetime: sceAudioOutClose releases the slot exactly once, a foreign or
# already-closed handle is INVALID_PORT, and a reopened port gets the released id back.
add_executable(test_audioout test_audioout.c)
target_link_libraries(test_audioout PRIVATE p2core)
p2_warnings(test_audioout)
add_test(NAME audioout COMMAND test_audioout)

# The composition's atlas-cache rule: an empty decode is retried only when the texture memory now
# holds bytes, and no more than once every three seconds.
add_executable(test_compose_cache test_compose_cache.c)
target_link_libraries(test_compose_cache PRIVATE p2core)
p2_warnings(test_compose_cache)
add_test(NAME compose_cache COMMAND test_compose_cache)

# libSceUserService's event queue: one Login event for the one user, consumed once,
# with the 8-byte {event, userId} record the guest's polling loop reads.
# The decode is spread over frames so no presented frame pays the whole 137.9 ms: one slice per frame
# and each slice bounded by its own budget (2026-12-09 (bk)).
add_executable(test_compose_slice test_compose_slice.c)
target_link_libraries(test_compose_slice PRIVATE p2core)
p2_warnings(test_compose_slice)
add_test(NAME compose_slice COMMAND test_compose_slice)

add_executable(test_user_event test_user_event.c)
target_link_libraries(test_user_event PRIVATE p2core)
p2_warnings(test_user_event)
add_test(NAME user_event COMMAND test_user_event)

# The exports added or re-bound in the 2026-12-08 audit: the signed/unsigned strconversions
# at their two imported NIDs, the libm entry points, the RTC clock base, and the five GNM
# NIDs that were registered one byte off and could never match the image's import.
add_executable(test_libc_exports test_libc_exports.c)
target_link_libraries(test_libc_exports PRIVATE p2core)
p2_warnings(test_libc_exports)
add_test(NAME libc_exports COMMAND test_libc_exports)

# libkernel's sceKernelVirtualQuery: the 72-byte OrbisVirtualQueryInfo layout at the offsets
# the guest itself reads (is_direct at +0x20 bit 1, memory type at +0x1c), the error answers,
# and that ordinary mapped memory is reported as flexible and NOT as direct.
add_executable(test_virtualquery test_virtualquery.c)
target_link_libraries(test_virtualquery PRIVATE p2core)
p2_warnings(test_virtualquery)
add_test(NAME virtualquery COMMAND test_virtualquery)

# libSceNet and the libScePosix socket entries on a real loopback socket: a descriptor
# from sceNetSocket is bindable, sendto reaches recvfrom, an empty non-blocking receive
# answers -1 with EAGAIN rather than 0, and the sockaddr layout is the guest's own.
add_executable(test_libnet test_libnet.c)
target_link_libraries(test_libnet PRIVATE p2core)
p2_warnings(test_libnet)
add_test(NAME libnet COMMAND test_libnet)

# AGENTS.md "Every pass" items 7 and 8: every pass ends with one commit whose
# message is "pass <id>: <summary>", and its docs/BOOTLOG.md entry records both
# the reference sweep (with a docs/BLOCKER-REFERENCES.md section) and what the
# reference-emulator comparison did. This case fails while any of that is
# missing, so the commit, the sweep and the comparison are part of the
# checklist instead of an afterthought.
# libSceErrorDialog's status model: the engine polls UpdateStatus until FINISHED, and the
# unimplemented path answered 0 (NONE) forever - 21,471 calls in one 60 s run.
add_executable(test_errordialog test_errordialog.c)
target_link_libraries(test_errordialog PRIVATE p2core)
p2_warnings(test_errordialog)
add_test(NAME errordialog COMMAND test_errordialog)

# libSceNpWebApi's context/request lifecycle and offline SendRequest answer, the
# libSceMsgDialog empty-store system dialog and its overlay, and libSceNpCommerce.
add_executable(test_npwebapi test_npwebapi.c)
target_link_libraries(test_npwebapi PRIVATE p2core)
p2_warnings(test_npwebapi)
add_test(NAME npwebapi COMMAND test_npwebapi)

# The draw classifier that decides identity copy vs textured quad vs refusal: every one of the
# frame's 38 UI draws samples a full-size surface, so classifying by the source's size copied the
# whole surface and ignored the draw (2026-12-09 (mq)).
add_executable(test_compose_quad test_compose_quad.c)
target_link_libraries(test_compose_quad PRIVATE p2core)
p2_warnings(test_compose_quad)
add_test(NAME compose_quad COMMAND test_compose_quad)

# The V# descriptor decode: the front-end's colour slot is a field offset (+0x10) inside the same
# 32-byte record the position (+0x00) and UV (+0x18) slots address, so the base must be kept
# exactly and the high byte must survive (measured 2026-12-12 (ii)).
# The guest's vertex colour is the draw's declaration: the echo beside each glyph carries a lower
# alpha and must composite at that strength, while the head scaffold's opaque black keeps the
# program coefficient (2026-12-12 (ij)).
add_executable(test_vert_colour test_vert_colour.c)
target_link_libraries(test_vert_colour PRIVATE p2core)
p2_warnings(test_vert_colour)
add_test(NAME vert_colour COMMAND test_vert_colour)

add_executable(test_vsharp test_vsharp.c)
target_link_libraries(test_vsharp PRIVATE p2core)
p2_warnings(test_vsharp)
add_test(NAME vsharp COMMAND test_vsharp)

# The screen-manager transition rule behind the `[gate]` instrument: a null pending screen is not a
# transition, and reading its unset fields as "state -1, timer 0" sent a whole pass after a timer
# that was never running (2026-12-10 (cf)).
add_executable(test_screen_mgr test_screen_mgr.c)
target_link_libraries(test_screen_mgr PRIVATE p2core)
p2_warnings(test_screen_mgr)
add_test(NAME screen_mgr COMMAND test_screen_mgr)

# The app's loading edge rule behind the `[app] loading edge` line: the FinishLoadThreadProc tail
# sets 0x6ee once and 0x4039c1aa clears it again, so a sample after the clear must not read as
# "the load never finished" (2026-12-10 (cj)).
add_executable(test_app_loading test_app_loading.c)
target_link_libraries(test_app_loading PRIVATE p2core)
p2_warnings(test_app_loading)
add_test(NAME app_loading COMMAND test_app_loading)

# The gate term rule: `0x402ece70` is `A && B && ((C|D) & E)`, `C` is a call the probe may not
# have evaluated, and a term it did not evaluate must not be reported as a closed gate (ck).
add_executable(test_gate_terms test_gate_terms.c)
target_link_libraries(test_gate_terms PRIVATE p2core)
p2_warnings(test_gate_terms)
add_test(NAME gate_terms COMMAND test_gate_terms)

# The presenter's copy path: B8G8R8A8 -> R,G,B,A with pitch, extent mismatch leaving the
# destination untouched, alias clear, and missing-target fail-closed (2026-12-15 (ox)).
add_executable(test_presenter_copy test_presenter_copy.c)
target_link_libraries(test_presenter_copy PRIVATE p2core)
p2_warnings(test_presenter_copy)
add_test(NAME presenter_copy COMMAND test_presenter_copy)

# The guest's clip rectangle: the GCN addresses, the field widths, the intersection of two applied
# rectangles, and the empty written rectangle that discards the draw (2026-12-12 (ik)).
add_executable(test_clip_rect test_clip_rect.c)
target_link_libraries(test_clip_rect PRIVATE p2core)
p2_warnings(test_clip_rect)
add_test(NAME clip_rect COMMAND test_clip_rect)

# The GPU module executes a frame and hands back its pixels: the offscreen target and the
# readback are what every later Vulkan pass (draw, frame compare) is measured with.
if(TARGET p2gpu)
  # CB_BLEND0_CONTROL decode: source-over, additive, enable bit and separate alpha fields
  # (the renderer previously hardcoded SrcAlpha/OneMinusSrcAlpha for every blended draw).
  add_executable(test_blend_state test_blend_state.cpp)
  target_include_directories(test_blend_state PRIVATE ${CMAKE_SOURCE_DIR}/gpu)
  p2_warnings(test_blend_state)
  add_test(NAME blend_state COMMAND test_blend_state)

  add_executable(test_gpu_frame test_gpu_frame.c)
  target_link_libraries(test_gpu_frame PRIVATE p2gpu)
  set_target_properties(test_gpu_frame PROPERTIES LINKER_LANGUAGE CXX)
  p2_warnings(test_gpu_frame)
  add_test(NAME gpu_frame COMMAND test_gpu_frame)

  # A synthetic GNM-shaped stream (SET_SH_REG, SET_RESOURCES, DRAW_INDEX_AUTO) through
  # p2_gpu_submit: the decoded state names the vertex window and the bound texture, and the
  # readback must show the interpolated quad scaled by the sampled texture.
  add_executable(test_gpu_stream test_gpu_stream.c)
  target_link_libraries(test_gpu_stream PRIVATE p2gpu)
  set_target_properties(test_gpu_stream PROPERTIES LINKER_LANGUAGE CXX)
  p2_warnings(test_gpu_stream)
  add_test(NAME gpu_stream COMMAND test_gpu_stream)

  # The same stream through the guest-facing ABI: the command buffer is built in emulated guest
  # memory and submitted only with sceGnmSubmitCommandBuffers, which hands its bytes to the
  # Vulkan backend (P2_GPU_BACKEND=1). A draw that stops at the HLE boundary produces no pixels.
  add_executable(test_gnm_hle test_gnm_hle.c)
  target_link_libraries(test_gnm_hle PRIVATE p2core)
  set_target_properties(test_gnm_hle PROPERTIES LINKER_LANGUAGE CXX)
  p2_warnings(test_gnm_hle)
  add_test(NAME gnm_hle COMMAND test_gnm_hle)

  # The GPU address resolver: a full 64-bit direct-pool address near the pool end must
  # resolve to the pool bytes (or NULL when the probe runs past the mapped end), never to
  # a guest-heap block whose low 32 bits match.
  add_executable(test_gnm_resolve test_gnm_resolve.c)
  target_link_libraries(test_gnm_resolve PRIVATE p2core)
  set_target_properties(test_gnm_resolve PROPERTIES LINKER_LANGUAGE CXX)
  p2_warnings(test_gnm_resolve)
  add_test(NAME gnm_resolve COMMAND test_gnm_resolve)

  # The real guest T#/S# words decode to the measured Display2DThin RGBA8
  # surface and bilinear/wrap sampler; the detile walk places each synthetic
  # texel at the offset the shadPS4 tiling tables name.
  add_executable(test_guest_texture test_guest_texture.cpp)
  target_include_directories(test_guest_texture PRIVATE ${CMAKE_SOURCE_DIR}/gpu)
  target_link_libraries(test_guest_texture PRIVATE p2gpu)
  set_target_properties(test_guest_texture PROPERTIES LINKER_LANGUAGE CXX)
  p2_warnings(test_guest_texture)
  add_test(NAME guest_texture COMMAND test_guest_texture)

  # The PM4/DCB walker on the guest's captured packet stream: the type-0 data
  # word at dword 624 is skipped, the SET_CONTEXT_REG packet that follows is
  # decoded, and a genuine type-0 register write still decodes as a packet.
  add_executable(test_pm4_walk test_pm4_walk.cpp)
  target_include_directories(test_pm4_walk PRIVATE ${CMAKE_SOURCE_DIR}/gpu)
  target_link_libraries(test_pm4_walk PRIVATE p2gpu)
  set_target_properties(test_pm4_walk PROPERTIES LINKER_LANGUAGE CXX)
  p2_warnings(test_pm4_walk)
  add_test(NAME pm4_walk COMMAND test_pm4_walk)

  # Vertex user constants are a per-draw UBO: two translations with different
  # values return the same module, and an offset past the 16-dword block fails
  # by name instead of reading zero.
  add_executable(test_shader_cache test_shader_cache.cpp)
  target_include_directories(test_shader_cache PRIVATE ${CMAKE_SOURCE_DIR}/gpu)
  target_link_libraries(test_shader_cache PRIVATE p2gpu)
  set_target_properties(test_shader_cache PROPERTIES LINKER_LANGUAGE CXX)
  p2_warnings(test_shader_cache)
  add_test(NAME shader_cache COMMAND test_shader_cache)

  # The vertex-stream slice for a base-vertex draw: GCN adds VGT_INDX_OFFSET to every
  # index, so a sequential draw copies only index_count records at first_vertex, not the
  # whole prefix (the prefix copy leaked 4.8 GB of vertex buffers in (ps)).
  add_executable(test_vertex_window test_vertex_window.cpp)
  target_include_directories(test_vertex_window PRIVATE ${CMAKE_SOURCE_DIR}/gpu)
  target_link_libraries(test_vertex_window PRIVATE p2gpu)
  set_target_properties(test_vertex_window PROPERTIES LINKER_LANGUAGE CXX)
  p2_warnings(test_vertex_window)
  add_test(NAME vertex_window COMMAND test_vertex_window)
endif()

find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME pass_commit
         COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/check_pass_commit.py)
