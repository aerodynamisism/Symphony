cmake_minimum_required(VERSION 3.20)
project(symphony VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

option(P2_BUILD_GPU "Build the Vulkan renderer module" ON)
option(P2_BUILD_TESTS "Build unit tests" ON)

# SDL3 supplies controller input (libScePad) and, in player mode, the window whose
# Vulkan surface the translated targets present into (docs/ARCHITECTURE.md).
find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL3 REQUIRED IMPORTED_TARGET sdl3)

# Warnings are the project's floor, not a per-target decision.
function(p2_warnings target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W3)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra)
  endif()
endfunction()

# GPU first: the HLE runtime links the backend, so libSceGnmDriver's submit exports can hand a
# guest command buffer to it (gpu/CMakeLists.txt defines p2gpu when P2_BUILD_GPU is ON).
if(P2_BUILD_GPU)
  add_subdirectory(gpu)
endif()

add_subdirectory(src)

if(P2_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
