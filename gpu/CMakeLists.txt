# The GPU translation core. It is a separate library because the HLE runtime
# must be able to run without it (headless boot and tests), and because the
# plan is to grow it into a vendored derivative of shadPS4's video core.
find_package(Vulkan QUIET)

add_library(p2gpu STATIC
    p2gpu.cpp
    command_processor.cpp
    gcn_decode.cpp
    bootstrap_shaders.cpp
    guest_texture.cpp
    shader_translator.cpp
    renderer.cpp
    resources.cpp
)
target_include_directories(p2gpu PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(p2gpu PRIVATE cxx_std_20)
p2_warnings(p2gpu)

if(Vulkan_FOUND)
  target_compile_definitions(p2gpu PRIVATE P2_HAVE_VULKAN=1)
  # SDL3 creates the player window and its Vulkan surface; input uses the same library.
  target_link_libraries(p2gpu PUBLIC Vulkan::Vulkan PkgConfig::SDL3)
  message(STATUS "p2gpu: Vulkan ${Vulkan_VERSION} found")
else()
  message(STATUS "p2gpu: Vulkan headers not found — the renderer builds without them")
endif()
