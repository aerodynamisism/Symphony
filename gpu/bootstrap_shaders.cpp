#include "bootstrap_shaders.hpp"
#include "gcn_decode.hpp"

namespace p2gpu {

/* SPIR-V constants used here (all from the spec's grammar):
 *   capabilities  Shader = 1
 *   addressing    0 = Logical, memory model 1 = GLSL450
 *   execution     0 = Vertex, 4 = Fragment, 7 = OriginUpperLeft
 *   storage       0 = UniformConstant, 1 = Input, 3 = Output
 *   decoration    11 = BuiltIn, 30 = Location, 33 = Binding, 34 = DescriptorSet
 *   BuiltIn 0 = Position
 *
 * Vertex inputs: location 0 vec4 position, location 1 vec4 colour, location 2 vec2 uv.
 * Fragment: colour_out = colour_in * texture(set 0, binding 1, uv_in).
 * The texture binding is what SET_RESOURCES fills; an unbound draw samples a 1x1 white image,
 * so its output is the vertex colour alone. */
std::vector<uint32_t> buildBootstrapVertexShader() {
    SpirvBuilder b(SpirvTarget::Vertex);
    b.addCapability(1);
    b.addMemoryModel(0, 1);

    const uint32_t in_pos = b.reserveId();
    const uint32_t in_col = b.reserveId();
    const uint32_t in_uv = b.reserveId();
    const uint32_t out_pos = b.reserveId();
    const uint32_t out_col = b.reserveId();
    const uint32_t out_uv = b.reserveId();
    (void)b.addEntryPoint(0, "main",
                          {in_pos, in_col, in_uv, out_pos, out_col, out_uv});

    b.addDecorations(in_pos, 30, 0);
    b.addDecorations(in_col, 30, 1);
    b.addDecorations(in_uv, 30, 2);
    b.addDecorations(out_pos, 11, 0);
    b.addDecorations(out_col, 30, 0);
    b.addDecorations(out_uv, 30, 1);

    const uint32_t void_type = b.addTypeVoid();
    const uint32_t f32 = b.addTypeFloat(32);
    const uint32_t v4 = b.addTypeVector(f32, 4);
    const uint32_t v2 = b.addTypeVector(f32, 2);
    const uint32_t ptr_in_v4 = b.addTypePointer(1, v4);
    const uint32_t ptr_in_v2 = b.addTypePointer(1, v2);
    const uint32_t ptr_out_v4 = b.addTypePointer(3, v4);
    const uint32_t ptr_out_v2 = b.addTypePointer(3, v2);
    const uint32_t fn_type = b.addTypeFunction(void_type, {});

    b.addVariableWithId(in_pos, ptr_in_v4, 1);
    b.addVariableWithId(in_col, ptr_in_v4, 1);
    b.addVariableWithId(in_uv, ptr_in_v2, 1);
    b.addVariableWithId(out_pos, ptr_out_v4, 3);
    b.addVariableWithId(out_col, ptr_out_v4, 3);
    b.addVariableWithId(out_uv, ptr_out_v2, 3);

    b.addFunction(void_type, 0, fn_type);
    b.addLabel();
    const uint32_t p = b.addLoad(v4, in_pos);
    const uint32_t c = b.addLoad(v4, in_col);
    const uint32_t t = b.addLoad(v2, in_uv);
    b.addStore(out_pos, p);
    b.addStore(out_col, c);
    b.addStore(out_uv, t);
    b.addReturn();
    b.addFunctionEnd();
    return b.build();
}

std::vector<uint32_t> buildBootstrapFragmentShader() {
    SpirvBuilder b(SpirvTarget::Fragment);
    b.addCapability(1);
    b.addMemoryModel(0, 1);

    const uint32_t in_col = b.reserveId();
    const uint32_t in_uv = b.reserveId();
    const uint32_t out_col = b.reserveId();
    const uint32_t tex = b.reserveId();
    const uint32_t entry = b.addEntryPoint(4, "main", {in_col, in_uv, out_col});
    b.addSimpleExecutionMode(entry, 7);

    b.addDecorations(in_col, 30, 0);
    b.addDecorations(in_uv, 30, 1);
    b.addDecorations(out_col, 30, 0);
    b.addDecorations(tex, 34, 0);
    b.addDecorations(tex, 33, 1);

    const uint32_t void_type = b.addTypeVoid();
    const uint32_t f32 = b.addTypeFloat(32);
    const uint32_t v4 = b.addTypeVector(f32, 4);
    const uint32_t v2 = b.addTypeVector(f32, 2);
    const uint32_t ptr_in_v4 = b.addTypePointer(1, v4);
    const uint32_t ptr_in_v2 = b.addTypePointer(1, v2);
    const uint32_t ptr_out_v4 = b.addTypePointer(3, v4);
    /* 2D image, float sampled type, depth 0, not arrayed, not multisampled, sampled=1,
     * format Unknown(0). */
    const uint32_t img_type = b.addTypeImage(f32, 1, 0, 0, 0, 1, 0, 0);
    const uint32_t sampled_type = b.addTypeSampledImage(img_type);
    const uint32_t ptr_tex = b.addTypePointer(0, sampled_type);
    const uint32_t fn_type = b.addTypeFunction(void_type, {});

    b.addVariableWithId(in_col, ptr_in_v4, 1);
    b.addVariableWithId(in_uv, ptr_in_v2, 1);
    b.addVariableWithId(out_col, ptr_out_v4, 3);
    b.addVariableWithId(tex, ptr_tex, 0);

    b.addFunction(void_type, 0, fn_type);
    b.addLabel();
    const uint32_t c = b.addLoad(v4, in_col);
    const uint32_t uv = b.addLoad(v2, in_uv);
    const uint32_t image = b.addLoad(sampled_type, tex);
    const uint32_t texel = b.addImageSampleImplicitLod(v4, image, uv);
    const uint32_t shaded = b.addFMul(v4, c, texel);
    b.addStore(out_col, shaded);
    b.addReturn();
    b.addFunctionEnd();
    return b.build();
}

} // namespace p2gpu
