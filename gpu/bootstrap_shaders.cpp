#include "bootstrap_shaders.hpp"
#include "gcn_decode.hpp"

namespace p2gpu {

/* SPIR-V constants used here (all from the spec's grammar):
 *   capabilities  Shader = 1
 *   addressing    0 = Logical, memory model 1 = GLSL450
 *   execution     0 = Vertex, 4 = Fragment, 7 = OriginUpperLeft
 *   storage       1 = Input, 3 = Output
 *   decoration    11 = BuiltIn, 30 = Location; BuiltIn 0 = Position */
std::vector<uint32_t> buildBootstrapVertexShader() {
    SpirvBuilder b(SpirvTarget::Vertex);
    b.addCapability(1);
    b.addMemoryModel(0, 1);

    const uint32_t in_pos = b.reserveId();
    const uint32_t in_col = b.reserveId();
    const uint32_t out_pos = b.reserveId();
    const uint32_t out_col = b.reserveId();
    (void)b.addEntryPoint(0, "main", {in_pos, in_col, out_pos, out_col});

    b.addDecorations(in_pos, 30, 0);
    b.addDecorations(in_col, 30, 1);
    b.addDecorations(out_pos, 11, 0);
    b.addDecorations(out_col, 30, 0);

    const uint32_t void_type = b.addTypeVoid();
    const uint32_t f32 = b.addTypeFloat(32);
    const uint32_t v4 = b.addTypeVector(f32, 4);
    const uint32_t ptr_in = b.addTypePointer(1, v4);
    const uint32_t ptr_out = b.addTypePointer(3, v4);
    const uint32_t fn_type = b.addTypeFunction(void_type, {});

    b.addVariableWithId(in_pos, ptr_in, 1);
    b.addVariableWithId(in_col, ptr_in, 1);
    b.addVariableWithId(out_pos, ptr_out, 3);
    b.addVariableWithId(out_col, ptr_out, 3);

    b.addFunction(void_type, 0, fn_type);
    b.addLabel();
    const uint32_t p = b.addLoad(v4, in_pos);
    const uint32_t c = b.addLoad(v4, in_col);
    b.addStore(out_pos, p);
    b.addStore(out_col, c);
    b.addReturn();
    b.addFunctionEnd();
    return b.build();
}

std::vector<uint32_t> buildBootstrapFragmentShader() {
    SpirvBuilder b(SpirvTarget::Fragment);
    b.addCapability(1);
    b.addMemoryModel(0, 1);

    const uint32_t in_col = b.reserveId();
    const uint32_t out_col = b.reserveId();
    const uint32_t entry = b.addEntryPoint(4, "main", {in_col, out_col});
    b.addSimpleExecutionMode(entry, 7);

    b.addDecorations(in_col, 30, 0);
    b.addDecorations(out_col, 30, 0);

    const uint32_t void_type = b.addTypeVoid();
    const uint32_t f32 = b.addTypeFloat(32);
    const uint32_t v4 = b.addTypeVector(f32, 4);
    const uint32_t ptr_in = b.addTypePointer(1, v4);
    const uint32_t ptr_out = b.addTypePointer(3, v4);
    const uint32_t fn_type = b.addTypeFunction(void_type, {});

    b.addVariableWithId(in_col, ptr_in, 1);
    b.addVariableWithId(out_col, ptr_out, 3);

    b.addFunction(void_type, 0, fn_type);
    b.addLabel();
    const uint32_t c = b.addLoad(v4, in_col);
    b.addStore(out_col, c);
    b.addReturn();
    b.addFunctionEnd();
    return b.build();
}

} // namespace p2gpu
