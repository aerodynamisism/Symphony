add_library(p2core STATIC
  loader/self.c
  loader/elf.c
  loader/dynlib.c
  boot/boot.c
  boot/dispatch.c
  runtime/runtime_file.c
  runtime/runtime_memory.c
  runtime/modules.c
  runtime/printf.c
  runtime/modules/libc.c
  runtime/modules/libkernel.c
  runtime/modules/libfios2.c
  runtime/modules/libvideoout.c
  runtime/modules/libgnmdriver.c
  runtime/modules/p2rtti.c
  runtime/modules/p2front.c
  runtime/modules/p2gate.c
  runtime/modules/p2input.c
  runtime/modules/libsystemservice.c
  runtime/modules/libnetctl.c
  runtime/modules/liberrordialog.c
  runtime/modules/libnet.c
  runtime/modules/libaudioout.c
  runtime/modules/libajm.c
  runtime/modules/libuserservice.c
  runtime/modules/libpad.c
  runtime/modules/libcommondialog.c
  runtime/modules/libsavedatadialog.c
  runtime/modules/libsavedata.c
  runtime/modules/libnpmanager.c
  runtime/modules/libnpwebapi.c
  runtime/modules/libmsgdialog.c
  runtime/modules/libnpcommerce.c
  runtime/modules/libappcontent.c
  runtime/modules/librtc.c
  runtime/modules/ehexcept.c
  runtime/modules/ehexcept_raise.cpp
  # ATRAC9 decoder: MIT, vendored; see third_party/libatrac9/PROVENANCE-symphony.md.
  ../third_party/libatrac9/libatrac9.c
  ../third_party/libatrac9/decoder.c
  ../third_party/libatrac9/decinit.c
  ../third_party/libatrac9/bit_reader.c
  ../third_party/libatrac9/bit_allocation.c
  ../third_party/libatrac9/band_extension.c
  ../third_party/libatrac9/quantization.c
  ../third_party/libatrac9/scale_factors.c
  ../third_party/libatrac9/imdct.c
  ../third_party/libatrac9/tables.c
  ../third_party/libatrac9/unpack.c
  ../third_party/libatrac9/utility.c
  ../third_party/libatrac9/huffCodes.c
)

target_include_directories(p2core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/libatrac9)
# libkernel's thread exports are host pthreads (docs/MODULES.md).
# stdc++ is the guest's C++ exception runtime: its __cxa_*/unwinder entry points are
# forwarded to the host's (src/runtime/modules/ehexcept.c).
find_package(Threads REQUIRED)
# Controllers are read through SDL3 (docs/MODULES.md, libScePad): it is the input
# backend only. Presentation stays Vulkan; no SDL video or renderer is created.
find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL3 REQUIRED IMPORTED_TARGET sdl3)
target_link_libraries(p2core PUBLIC Threads::Threads m stdc++ PkgConfig::SDL3)

# libSceGnmDriver's submission exports hand the guest's command buffer to the Vulkan backend
# (P2_GPU_BACKEND=1). The backend is optional so the runtime still builds without Vulkan.
if(TARGET p2gpu)
  target_link_libraries(p2core PUBLIC p2gpu)
  target_include_directories(p2core PRIVATE ${CMAKE_SOURCE_DIR}/gpu/include)
  target_compile_definitions(p2core PRIVATE P2_HAVE_GPU=1)
endif()
p2_warnings(p2core)

# The composition's per-pixel loop is what a title frame costs, and `-O2` leaves it un-inlined in
# places and un-vectorised. `-O3` changes no IEEE result (it adds inlining and loop transforms; no
# fast-math flag is added), which the frame hashes check. Measured 2026-12-14 (oh).
if (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  set_source_files_properties(runtime/modules/libgnmdriver.c PROPERTIES COMPILE_OPTIONS "-O3;-funroll-loops")
endif ()

add_executable(p2probe main.c)
target_link_libraries(p2probe PRIVATE p2core)
p2_warnings(p2probe)

# The boot harness executes the game's own entry point (docs/ROADMAP.md, M1).
add_executable(p2boot boot_main.c)
target_link_libraries(p2boot PRIVATE p2core)
p2_warnings(p2boot)
# Keeps function names in the symbol table so the heap's release reporting can name
# the host owner of a double release (docs/BOOTLOG.md, 2026-12-05 (g)).
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_link_options(p2boot PRIVATE -rdynamic)
endif()
