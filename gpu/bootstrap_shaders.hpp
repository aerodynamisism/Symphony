/* The bootstrap shaders for the first indexed draw.
 *
 * The guest's own shaders are lifted by the GCN translator, which is still a stub (B71): it cannot
 * produce a module that validates. These two modules are hand-built with SpirvBuilder and obey
 * the SPIR-V 1.0 layout: a vertex shader that forwards a vec4 position (location 0) and a vec4
 * colour (location 1) to gl_Position and to a smooth location-0 output, and a fragment shader
 * that writes its location-0 input to the colour attachment. The rasterizer interpolates the
 * colour between the two stages, so a draw through them proves the vertex-to-fragment path.
 *
 * They are the pipeline the renderer creates until the translator replaces them; each module is
 * checked by the gpu_frame test with spirv-val on the host.
 */
#pragma once

#include <cstdint>
#include <vector>

namespace p2gpu {

std::vector<uint32_t> buildBootstrapVertexShader();
std::vector<uint32_t> buildBootstrapFragmentShader();

} // namespace p2gpu
