/* GCN to SPIR-V translation.
 *
 * Ported reference: shadPS4 (GPL-2.0-or-later), src/shader_recompiler.
 *   - encoding masks, field extraction and instruction lengths:
 *     frontend/opcodes.h:2384-2428 (InstEncoding), frontend/decode.cpp:19-47
 *     (GetInstructionEncoding), :61-104 (length), :521-694 (SOP1/SOPP/SOPC/
 *     SOPK/SOP2/VOP1/VOPC/VOP2/SMRD/VINTRP/VOP3/MIMG/EXP field layouts).
 *   - opcode numbers: frontend/opcodes.h:12-260 (SOP2/SOPK/SOP1/SOPC/SOPP/
 *     SMRD/VOP2), :749-820 (VOP1), :1067-1075 (VINTRP), :1294-1354 (MIMG),
 *     :1391-1396 (EXP).
 *   - operand fields and inline constants: frontend/decode.cpp:333-352
 *     (getOperandField), frontend/opcodes.h:2562-2591 (OperandField),
 *     frontend/translate/translate.cpp:356-441 (inline constant values).
 *   - SMRD control: frontend/instruction.h:133-140.
 *   - VINTRP/EXP control: frontend/instruction.h:233-248.
 *   - lowering of moves/ALU: frontend/translate/vector_alu.cpp (V_MOV_B32,
 *     V_MUL_F32, V_ADD_F32), scalar_alu.cpp (S_MOV_B32 with literal).
 *   - interpolation: frontend/translate/vector_interpolation.cpp:66-122
 *     (V_INTERP_P2 becomes the attribute load; P1 is a no-op on a backend with
 *     fixed-function interpolation, as in the reference's non-manual path).
 *   - exports: frontend/translate/export.cpp:240-251 (position and parameter
 *     exports, target numbering) and :174-232 (render-target export).
 *   - image sample: frontend/translate/vector_memory.cpp:700-715
 *     (IMAGE_SAMPLE: address VGPR, T#/S# sources, dmask writeback).
 *   - module shape (capability, memory model, entry point, execution mode,
 *     OpType, OpFunction and OpLabel ordering): backend/spirv/emit_spirv.cpp
 *     :30-120 and backend/spirv/spirv_emit_context.cpp:120-220.
 *
 * The module writer below is this port's own (the reference's Sirit-based
 * builder is not vendored); every GCN opcode it accepts is decoded with the
 * field layouts above and lowered with the semantics of the cited function.
 * Opcodes outside the set the guest's programs use are refused with their
 * name, encoding and offset rather than guessed.
 */
#include "shader_translator.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <limits>
#include <unordered_map>

namespace p2gpu {
namespace {

uint64_t g_translated = 0;
uint64_t g_unsupported = 0;
std::vector<uint32_t> g_last_vs;
std::vector<uint32_t> g_last_ps;

/* ------------------------------------------------------------------ decode */

enum class Enc {
    Illegal,
    Sop1,
    Sopp,
    Sopc,
    Vop1,
    Vop2,
    Vop3,
    Smrd,
    Vintrp,
    Mimg,
    Exp,
    Other,
};

struct Operand {
    enum class Kind { None, Sgpr, Vgpr, Literal } kind = Kind::None;
    uint32_t code = 0;
};

struct Inst {
    Enc enc = Enc::Illegal;
    uint32_t opcode = 0;
    uint32_t offset = 0;       // dword offset in the program body
    uint32_t raw[3] = {0, 0, 0};
    uint32_t length = 1;
    Operand src[4];
    int src_count = 0;
    int vdst = -1;
    int sdst = -1;
    // VINTRP
    uint32_t attr = 0;
    uint32_t chan = 0;
    // EXP
    uint32_t en = 0;
    uint32_t target = 0;
    // MIMG
    uint32_t dmask = 0;
    bool unrm = false;
    int vaddr = -1;
    int vdata = -1;
};

static uint32_t bits(uint64_t v, uint32_t hi, uint32_t lo) {
    const uint64_t width = hi - lo + 1;
    return static_cast<uint32_t>((v >> lo) & ((width >= 64) ? ~0ull : ((1ull << width) - 1)));
}

static bool is_sgpr(uint32_t code) { return code <= 103; }
static bool is_vgpr(uint32_t code) { return code >= 256 && code <= 511; }

static Operand operand(uint32_t code) {
    Operand o;
    if (is_sgpr(code)) {
        o.kind = Operand::Kind::Sgpr;
        o.code = code;
    } else if (is_vgpr(code)) {
        o.kind = Operand::Kind::Vgpr;
        o.code = code - 256;
    } else if (code == 255) {
        o.kind = Operand::Kind::Literal;
        o.code = 0;
    } else {
        // Inline constant; kept as a code and resolved by the translator.
        o.kind = Operand::Kind::Literal;
        o.code = code;
    }
    return o;
}

static const char* enc_name(Enc e) {
    switch (e) {
        case Enc::Sop1: return "SOP1";
        case Enc::Sopp: return "SOPP";
        case Enc::Sopc: return "SOPC";
        case Enc::Vop1: return "VOP1";
        case Enc::Vop2: return "VOP2";
        case Enc::Vop3: return "VOP3";
        case Enc::Smrd: return "SMRD";
        case Enc::Vintrp: return "VINTRP";
        case Enc::Mimg: return "MIMG";
        case Enc::Exp: return "EXP";
        case Enc::Other: return "other";
        default: return "illegal";
    }
}

static const char* sop1_name(uint32_t op) {
    static const char* const n[] = {"s_mov_b32", "s_mov_b64", "s_cmov_b32", "s_cmov_b64",
                                    "s_not_b32", "s_not_b64", "s_wqm_b32", "s_wqm_b64"};
    return op < 8 ? n[op] : "s_op_sop1";
}
static const char* sopp_name(uint32_t op) {
    switch (op) {
        case 0: return "s_nop";
        case 1: return "s_endpgm";
        case 12: return "s_waitcnt";
        default: return "s_op_sopp";
    }
}
static const char* vop1_name(uint32_t op) {
    switch (op) {
        case 0: return "v_nop";
        case 1: return "v_mov_b32";
        default: return "v_op_vop1";
    }
}
static const char* vop2_name(uint32_t op) {
    switch (op) {
        case 3: return "v_add_f32";
        case 4: return "v_sub_f32";
        case 5: return "v_subrev_f32";
        case 8: return "v_mul_f32";
        case 15: return "v_min_f32";
        case 16: return "v_max_f32";
        case 31: return "v_mad_f32";
        default: return "v_op_vop2";
    }
}
static const char* vop3_name(uint32_t op) {
    switch (op) {
        case 3: return "v_add_f32";
        case 4: return "v_sub_f32";
        case 5: return "v_subrev_f32";
        case 8: return "v_mul_f32";
        case 15: return "v_min_f32";
        case 16: return "v_max_f32";
        default: return "v_op_vop3";
    }
}
static const char* smrd_name(uint32_t op) {
    static const char* const n[] = {
        "s_load_dword", "s_load_dwordx2", "s_load_dwordx4", "s_load_dwordx8",
        "s_load_dwordx16", "s_load_dwordx16+5", "s_load_dwordx16+6", "s_load_dwordx16+7",
        "s_buffer_load_dword", "s_buffer_load_dwordx2", "s_buffer_load_dwordx4",
        "s_buffer_load_dwordx8", "s_buffer_load_dwordx16"};
    return op < 13 ? n[op] : "s_op_smrd";
}
static const char* vintrp_name(uint32_t op) {
    switch (op) {
        case 0: return "v_interp_p1_f32";
        case 1: return "v_interp_p2_f32";
        case 2: return "v_interp_mov_f32";
        default: return "v_op_vintrp";
    }
}
static const char* mimg_name(uint32_t op) {
    switch (op) {
        case 32: return "image_sample";
        case 39: return "image_sample_lz";
        default: return "image_op_mimg";
    }
}
static const char* exp_name(uint32_t target) {
    static char buf[32];
    if (target == 12) return "exp pos0";
    if (target >= 32 && target < 48) {
        snprintf(buf, sizeof buf, "exp param%u", target - 32);
        return buf;
    }
    if (target < 8) {
        snprintf(buf, sizeof buf, "exp mrt%u", target);
        return buf;
    }
    return "exp other";
}

/* Encoding detection, same order and masks as shadPS4 decode.cpp:19-47. */
static Enc detect(uint32_t w) {
    const uint32_t e9 = (w >> 23) & 0x1FFu;
    if (e9 == 0x17Du) return Enc::Sop1;
    if (e9 == 0x17Fu) return Enc::Sopp;
    if (e9 == 0x17Eu) return Enc::Sopc;
    const uint32_t e7 = (w >> 25) & 0x7Fu;
    if (e7 == 0x3Fu) return Enc::Vop1;
    if (e7 == 0x3Eu) return Enc::Other; // VOPC
    switch ((w >> 26) & 0x3Fu) {
        case 0x34u: return Enc::Vop3;
        case 0x3Eu: return Enc::Exp;
        case 0x32u: return Enc::Vintrp;
        case 0x3Cu: return Enc::Mimg;
        case 0x33u: return Enc::Other; // VOP3P
        case 0x36u: return Enc::Other; // DS
        case 0x38u: return Enc::Other; // MUBUF
        case 0x3Au: return Enc::Other; // MTBUF
        default: break;
    }
    if (((w >> 27) & 0x1Fu) == 0x18u) return Enc::Smrd;
    if (((w >> 28) & 0xFu) == 0xBu) return Enc::Other; // SOPK
    if (((w >> 30) & 0x3u) == 0x2u) return Enc::Other; // SOP2
    if (((w >> 31) & 0x1u) == 0x0u) return Enc::Vop2;
    return Enc::Illegal;
}

static void decode(const uint32_t* code, size_t count, size_t at, Inst& inst, std::string& err) {
    inst = Inst();
    inst.offset = static_cast<uint32_t>(at);
    const uint32_t w = code[at];
    inst.raw[0] = w;
    inst.enc = detect(w);

    switch (inst.enc) {
        case Enc::Sop1: {
            inst.length = 1;
            inst.opcode = bits(w, 15, 8);
            inst.sdst = static_cast<int>(bits(w, 22, 16));
            inst.src[0] = operand(bits(w, 7, 0));
            inst.src_count = 1;
            if (inst.src[0].kind == Operand::Kind::Literal && inst.src[0].code == 0) {
                if (at + 1 >= count) {
                    err = "s_mov_b32 literal runs past the program";
                    return;
                }
                inst.src[0].code = code[at + 1];
                inst.raw[1] = code[at + 1];
                inst.length = 2;
            }
            return;
        }
        case Enc::Sopp: {
            inst.opcode = bits(w, 22, 16);
            return;
        }
        case Enc::Sopc:
        case Enc::Other:
            return;
        case Enc::Vop1: {
            inst.opcode = bits(w, 16, 9);
            inst.vdst = static_cast<int>(bits(w, 24, 17));
            inst.src[0] = operand(bits(w, 8, 0));
            inst.src_count = 1;
            if (inst.src[0].kind == Operand::Kind::Literal && inst.src[0].code == 0) {
                if (at + 1 >= count) {
                    err = "VOP1 literal runs past the program";
                    return;
                }
                inst.src[0].code = code[at + 1];
                inst.raw[1] = code[at + 1];
                inst.length = 2;
            }
            return;
        }
        case Enc::Vop2: {
            inst.opcode = bits(w, 30, 25);
            inst.vdst = static_cast<int>(bits(w, 24, 17));
            inst.src[0] = operand(bits(w, 8, 0));
            inst.src[1].kind = Operand::Kind::Vgpr;
            inst.src[1].code = bits(w, 16, 9);
            inst.src_count = 2;
            if (inst.src[0].kind == Operand::Kind::Literal && inst.src[0].code == 0) {
                if (at + 1 >= count) {
                    err = "VOP2 literal runs past the program";
                    return;
                }
                inst.src[0].code = code[at + 1];
                inst.raw[1] = code[at + 1];
                inst.length = 2;
            }
            return;
        }
        case Enc::Vop3: {
            if (at + 1 >= count) {
                err = "VOP3 runs past the program";
                return;
            }
            const uint64_t q = static_cast<uint64_t>(w) |
                               (static_cast<uint64_t>(code[at + 1]) << 32);
            inst.raw[1] = code[at + 1];
            inst.length = 2;
            inst.opcode = bits(q, 25, 17) | (bits(q, 16, 16) << 9);
            inst.vdst = static_cast<int>(bits(q, 7, 0));
            inst.src[0] = operand(bits(q, 40, 32));
            inst.src[1] = operand(bits(q, 49, 41));
            inst.src[2] = operand(bits(q, 58, 50));
            inst.src_count = 3;
            return;
        }
        case Enc::Smrd: {
            inst.opcode = bits(w, 26, 22);
            inst.sdst = static_cast<int>(bits(w, 21, 15));
            inst.src[0].kind = Operand::Kind::Sgpr;
            inst.src[0].code = bits(w, 14, 9);
            inst.src_count = 1;
            return;
        }
        case Enc::Vintrp: {
            inst.opcode = bits(w, 17, 16);
            inst.vdst = static_cast<int>(bits(w, 25, 18));
            inst.src[0].kind = Operand::Kind::Vgpr;
            inst.src[0].code = bits(w, 7, 0);
            inst.chan = bits(w, 9, 8);
            inst.attr = bits(w, 15, 10);
            inst.src_count = 1;
            return;
        }
        case Enc::Mimg: {
            if (at + 1 >= count) {
                err = "MIMG runs past the program";
                return;
            }
            const uint64_t q = static_cast<uint64_t>(w) |
                               (static_cast<uint64_t>(code[at + 1]) << 32);
            inst.raw[1] = code[at + 1];
            inst.length = 2;
            inst.opcode = bits(q, 24, 18);
            inst.dmask = bits(q, 11, 8);
            inst.unrm = bits(q, 12, 12) != 0;
            inst.vaddr = static_cast<int>(bits(q, 39, 32));
            inst.vdata = static_cast<int>(bits(q, 47, 40));
            inst.src_count = 0;
            return;
        }
        case Enc::Exp: {
            if (at + 1 >= count) {
                err = "EXP runs past the program";
                return;
            }
            const uint64_t q = static_cast<uint64_t>(w) |
                               (static_cast<uint64_t>(code[at + 1]) << 32);
            inst.raw[1] = code[at + 1];
            inst.length = 2;
            inst.opcode = 0;
            inst.en = bits(q, 3, 0);
            inst.target = bits(q, 9, 4);
            for (uint32_t i = 0; i < 4; i++) {
                inst.src[i].kind = Operand::Kind::Vgpr;
                inst.src[i].code = bits(q, 39 + i * 8, 32 + i * 8);
            }
            inst.src_count = 4;
            return;
        }
        default:
            err = "illegal instruction encoding";
            return;
    }
}

/* ------------------------------------------------------------------ module */

class Module {
public:
    explicit Module(GcnStage stage) : stage_(stage) {}

    uint32_t id() { return next_++; }

    void capability(uint32_t cap) { put(caps_, 17, {cap}); }
    // OpMemoryModel Logical GLSL450.
    void memory_model() { put(mem_, 14, {0, 1}); }

    uint32_t typeVoid() {
        if (!void_) {
            void_ = id();
            put(types_, 19, {void_});
        }
        return void_;
    }
    uint32_t typeFloat() {
        if (!float_) {
            float_ = id();
            put(types_, 22, {float_, 32});
        }
        return float_;
    }
    uint32_t typeBool() {
        if (!bool_) {
            bool_ = id();
            put(types_, 20, {bool_});
        }
        return bool_;
    }
    uint32_t typeVec(uint32_t comp, uint32_t n) {
        const uint64_t key = (static_cast<uint64_t>(comp) << 8) | n;
        auto it = vecs_.find(key);
        if (it != vecs_.end()) return it->second;
        const uint32_t t = id();
        put(types_, 23, {t, comp, n});
        vecs_[key] = t;
        return t;
    }
    uint32_t typePtr(uint32_t storage, uint32_t pointee) {
        const uint64_t key = (static_cast<uint64_t>(storage) << 32) | pointee;
        auto it = ptrs_.find(key);
        if (it != ptrs_.end()) return it->second;
        const uint32_t t = id();
        put(types_, 32, {t, storage, pointee});
        ptrs_[key] = t;
        return t;
    }
    uint32_t typeImage2D() {
        if (!image_) {
            image_ = id();
            // sampled type, Dim=2D(1), Depth=0, Arrayed=0, MS=0, Sampled=1, Format=Unknown(0)
            put(types_, 25, {image_, typeFloat(), 1, 0, 0, 0, 1, 0});
        }
        return image_;
    }
    uint32_t typeSampledImage() {
        if (!sampled_) {
            sampled_ = id();
            put(types_, 27, {sampled_, typeImage2D()});
        }
        return sampled_;
    }
    uint32_t typeFunction(uint32_t ret) {
        const uint32_t t = id();
        put(types_, 33, {t, ret});
        return t;
    }

    uint32_t constFloat(float f) {
        uint32_t u;
        memcpy(&u, &f, 4);
        auto it = consts_.find(u);
        if (it != consts_.end()) return it->second;
        const uint32_t c = id();
        put(types_, 43, {typeFloat(), c, u});
        consts_[u] = c;
        return c;
    }
    uint32_t constUint(uint32_t v) {
        if (!uint_) {
            uint_ = id();
            put(types_, 21, {uint_, 32, 0});
        }
        const uint32_t c = id();
        put(types_, 43, {uint_, c, v});
        return c;
    }

    uint32_t variable(uint32_t ptr_type, uint32_t storage) {
        const uint32_t v = id();
        put(globals_, 59, {ptr_type, v, storage});
        return v;
    }
    void location(uint32_t target, uint32_t loc) { put(annot_, 71, {target, 30, loc}); }
    void builtin(uint32_t target, uint32_t b) { put(annot_, 71, {target, 11, b}); }
    void binding(uint32_t target, uint32_t set, uint32_t bind) {
        put(annot_, 71, {target, 34, set});
        put(annot_, 71, {target, 33, bind});
    }

    void entry(uint32_t exec_model) {
        // OpEntryPoint ExecutionModel EntryPoint Name <interface...>
        const uint32_t name0 = static_cast<uint32_t>('m') | (static_cast<uint32_t>('a') << 8) |
                               (static_cast<uint32_t>('i') << 16) |
                               (static_cast<uint32_t>('n') << 24);
        std::vector<uint32_t> ops = {exec_model, entry_id_, name0, 0u}; // "main\0"
        for (uint32_t v : interface_) ops.push_back(v);
        put(entry_section_, 15, ops);
        if (stage_ == GcnStage::Fragment)
            put(exec_, 16, {entry_id_, 7}); // OriginUpperLeft
    }
    void add_interface(uint32_t v) { interface_.push_back(v); }

    void begin_function() {
        typeVoid();
        const uint32_t ft = typeFunction(typeVoid());
        (void)ft;
        entry_id_ = id();
        function_ = entry_id_;
        put(func_, 54, {typeVoid(), function_, 0, ft});
        label_ = id();
        put(func_, 248, {label_});
    }
    void end_function() {
        put(func_, 253, {});
        put(func_, 56, {});
    }

    uint32_t load(uint32_t type, uint32_t ptr) {
        const uint32_t r = id();
        put(func_, 61, {type, r, ptr});
        return r;
    }
    void store(uint32_t ptr, uint32_t obj) { put(func_, 62, {ptr, obj}); }
    uint32_t construct(uint32_t type, const std::vector<uint32_t>& parts) {
        const uint32_t r = id();
        std::vector<uint32_t> ops = {type, r};
        ops.insert(ops.end(), parts.begin(), parts.end());
        put(func_, 80, ops);
        return r;
    }
    uint32_t extract(uint32_t type, uint32_t composite, uint32_t index) {
        const uint32_t r = id();
        put(func_, 81, {type, r, composite, index});
        return r;
    }
    uint32_t fop(uint32_t opcode, uint32_t lhs, uint32_t rhs) {
        const uint32_t r = id();
        put(func_, opcode, {typeFloat(), r, lhs, rhs});
        return r;
    }
    uint32_t image_sample(uint32_t sampled, uint32_t coord) {
        const uint32_t r = id();
        put(func_, 87, {typeVec(typeFloat(), 4), r, sampled, coord});
        return r;
    }

    std::vector<uint32_t> build() {
        std::vector<uint32_t> out = {0x07230203u, 0x00010000u, 0x00080001u, next_, 0};
        auto append = [&out](const std::vector<uint32_t>& s) {
            out.insert(out.end(), s.begin(), s.end());
        };
        append(caps_);
        append(mem_);
        append(entry_section_);
        append(exec_);
        append(annot_);
        append(types_);
        append(globals_);
        append(func_);
        out[3] = next_;
        return out;
    }

private:
    static void put(std::vector<uint32_t>& s, uint32_t opcode,
                    const std::vector<uint32_t>& ops) {
        s.push_back((static_cast<uint32_t>(1 + ops.size()) << 16) | opcode);
        s.insert(s.end(), ops.begin(), ops.end());
    }

    GcnStage stage_;
    uint32_t next_ = 1;
    uint32_t entry_id_ = 0;
    uint32_t function_ = 0;
    uint32_t label_ = 0;
    uint32_t void_ = 0, float_ = 0, bool_ = 0, uint_ = 0, image_ = 0, sampled_ = 0;
    std::unordered_map<uint64_t, uint32_t> vecs_;
    std::unordered_map<uint64_t, uint32_t> ptrs_;
    std::unordered_map<uint32_t, uint32_t> consts_;
    std::vector<uint32_t> caps_, mem_, entry_section_, exec_, annot_, types_, globals_, func_;
    std::vector<uint32_t> interface_;
};

/* --------------------------------------------------------------- lowering */

class Lowering {
public:
    Lowering(Module& m, GcnStage stage, const GcnVertexLayout& layout)
        : m_(m), stage_(stage), layout_(layout) {}

    bool run(const std::vector<Inst>& insts, GcnTranslation& out);

private:
    uint32_t sreg(uint32_t reg) {
        auto it = sgprs_.find(reg);
        return it == sgprs_.end() ? zero() : it->second;
    }
    uint32_t vreg(uint32_t reg) {
        auto it = vgprs_.find(reg);
        return it == vgprs_.end() ? zero() : it->second;
    }
    void set_s(uint32_t reg, uint32_t id) {
        sgprs_[reg] = id;
        out_max_sgpr_ = std::max(out_max_sgpr_, reg);
    }
    void set_v(uint32_t reg, uint32_t id) {
        vgprs_[reg] = id;
        out_max_vgpr_ = std::max(out_max_vgpr_, reg);
    }
    uint32_t zero() { return m_.constFloat(0.0f); }
    uint32_t value(const Operand& o, bool as_int = false);
    uint32_t param_input(uint32_t attr) {
        auto it = ps_inputs_.find(attr);
        return it == ps_inputs_.end() ? 0 : it->second;
    }

    Module& m_;
    GcnStage stage_;
    GcnVertexLayout layout_;
    std::unordered_map<uint32_t, uint32_t> sgprs_, vgprs_;
    std::unordered_map<uint32_t, uint32_t> ps_inputs_;
    std::unordered_map<uint32_t, uint32_t> vs_params_;   // param -> output var
    std::vector<uint32_t> ps_param_ids_;
    uint32_t pos_out_ = 0;
    uint32_t color_out_ = 0;
    uint32_t sampled_var_ = 0;
    uint32_t sampled_type_ = 0;
    uint32_t max_attr_ = 0;
    uint32_t out_max_sgpr_ = 0;
    uint32_t out_max_vgpr_ = 0;
    bool uses_texture_ = false;
};

uint32_t Lowering::value(const Operand& o, bool as_int) {
    float f = 0.0f;
    switch (o.kind) {
        case Operand::Kind::Sgpr: return sreg(o.code);
        case Operand::Kind::Vgpr: return vreg(o.code);
        case Operand::Kind::Literal:
            if (o.code >= 240 && o.code <= 248) {
                static const float table[] = {0.5f,  -0.5f, 1.0f,  -1.0f, 2.0f,
                                              -2.0f, 4.0f,  -4.0f, 0.15915494f};
                f = table[o.code - 240];
                return m_.constFloat(f);
            }
            if (o.code == 128) return m_.constFloat(0.0f);
            if (o.code >= 129 && o.code <= 192) {
                f = static_cast<float>(o.code - 128);
                return as_int ? m_.constUint(o.code - 128) : m_.constFloat(f);
            }
            if (o.code >= 193 && o.code <= 208) {
                f = -static_cast<float>(o.code - 192);
                return as_int ? m_.constUint(0u) : m_.constFloat(f);
            }
            {
                // Literal dword: a float or an integer bit pattern, same bits.
                uint32_t u = o.code;
                float ff;
                memcpy(&ff, &u, 4);
                return as_int ? m_.constUint(u) : m_.constFloat(ff);
            }
        default: return zero();
    }
}

bool Lowering::run(const std::vector<Inst>& insts, GcnTranslation& out) {
    // Pass 1: which parameters exist / which attributes the fragment stage reads.
    uint32_t max_param = 0;
    for (const Inst& in : insts) {
        if (stage_ == GcnStage::Vertex && in.enc == Enc::Exp && in.target >= 32 &&
            in.target < 48)
            max_param = std::max(max_param, in.target - 32);
        if (stage_ == GcnStage::Fragment &&
            (in.enc == Enc::Vintrp || in.enc == Enc::Mimg))
            max_attr_ = std::max(max_attr_, in.enc == Enc::Vintrp ? in.attr : 0u);
    }

    const uint32_t f32 = m_.typeFloat();

    struct PendingInput { uint32_t type, var, comps; };
    std::vector<PendingInput> pending_inputs;
    if (stage_ == GcnStage::Vertex) {
        // Inputs: one location per V#, components from the descriptor format.
        for (uint32_t i = 0; i < layout_.components.size(); i++) {
            const uint32_t comps = std::min<uint32_t>(4, std::max<uint32_t>(1, layout_.components[i]));
            const uint32_t ty = m_.typeVec(f32, comps);
            const uint32_t var = m_.variable(m_.typePtr(1, ty), 1);
            m_.location(var, i);
            m_.add_interface(var);
            pending_inputs.push_back({ty, var, comps});
        }
        // Position builtin output.
        const uint32_t v4 = m_.typeVec(f32, 4);
        pos_out_ = m_.variable(m_.typePtr(3, v4), 3);
        m_.builtin(pos_out_, 0);
        m_.add_interface(pos_out_);
        // Parameter outputs, one vec4 per exported PARAM slot.
        for (uint32_t p = 0; p <= max_param; p++) {
            if (p > 0 && max_param == 0) break;
            const uint32_t var = m_.variable(m_.typePtr(3, v4), 3);
            m_.location(var, p);
            m_.add_interface(var);
            vs_params_[p] = var;
        }
    } else {
        (void)f32;
        const uint32_t v4 = m_.typeVec(f32, 4);
        for (uint32_t p = 0; p <= max_attr_; p++) {
            const uint32_t var = m_.variable(m_.typePtr(1, v4), 1);
            m_.location(var, p);
            m_.add_interface(var);
            ps_inputs_[p] = var;
            ps_param_ids_.push_back(var);
        }
        color_out_ = m_.variable(m_.typePtr(3, v4), 3);
        m_.location(color_out_, 0);
        m_.add_interface(color_out_);
    }

    m_.begin_function();

    // Input loads happen inside the function, after its OpLabel.
    uint32_t input_vgpr = 0;
    for (const PendingInput& in : pending_inputs) {
        const uint32_t val = m_.load(in.type, in.var);
        for (uint32_t c = 0; c < in.comps; c++) {
            set_v(input_vgpr++, m_.extract(f32, val, c));
        }
    }

    for (const Inst& in : insts) {
        switch (in.enc) {
            case Enc::Sop1:
                if (in.opcode == 3) { // s_mov_b32
                    set_s(static_cast<uint32_t>(std::max(0, in.sdst)), value(in.src[0]));
                } else {
                    out.error = std::string(sop1_name(in.opcode)) + " is not supported (SOP1 opcode " +
                                std::to_string(in.opcode) + " at dword " + std::to_string(in.offset) + ")";
                    return false;
                }
                break;
            case Enc::Sopp:
                if (in.opcode == 0 || in.opcode == 12) break; // s_nop, s_waitcnt
                if (in.opcode == 1) break;                     // s_endpgm; return is emitted once
                out.error = std::string(sopp_name(in.opcode)) + " is not supported (SOPP opcode " +
                            std::to_string(in.opcode) + " at dword " + std::to_string(in.offset) + ")";
                return false;
            case Enc::Vop1:
                if (in.opcode == 0) break;
                if (in.opcode == 1) { // v_mov_b32
                    set_v(static_cast<uint32_t>(in.vdst), value(in.src[0]));
                    break;
                }
                out.error = std::string(vop1_name(in.opcode)) + " is not supported (VOP1 opcode " +
                            std::to_string(in.opcode) + " at dword " + std::to_string(in.offset) + ")";
                return false;
            case Enc::Vop2:
                if (in.opcode == 31 && in.vdst >= 0) { // v_mad_f32: D = S0*S1 + D
                    const uint32_t p = m_.fop(133, value(in.src[0]), value(in.src[1]));
                    set_v(static_cast<uint32_t>(in.vdst), m_.fop(129, p, vreg(in.vdst)));
                    break;
                }
                if (in.opcode == 15 || in.opcode == 16) {
                    out.error = std::string(vop2_name(in.opcode)) +
                                " is not supported (VOP2 opcode " + std::to_string(in.opcode) +
                                " at dword " + std::to_string(in.offset) + ")";
                    return false;
                }
                if (in.vdst < 0 || (in.opcode != 3 && in.opcode != 4 && in.opcode != 5 &&
                                    in.opcode != 8)) {
                    out.error = std::string(vop2_name(in.opcode)) + " is not supported (VOP2 opcode " +
                                std::to_string(in.opcode) + " at dword " + std::to_string(in.offset) + ")";
                    return false;
                }
                {
                    uint32_t a = value(in.src[0]);
                    uint32_t b = value(in.src[1]);
                    uint32_t r = 0;
                    if (in.opcode == 3) r = m_.fop(129, a, b);
                    else if (in.opcode == 4) r = m_.fop(131, a, b);
                    else if (in.opcode == 5) r = m_.fop(131, b, a);
                    else r = m_.fop(133, a, b);
                    set_v(static_cast<uint32_t>(in.vdst), r);
                }
                break;
            case Enc::Vop3: {
                if (!(in.opcode == 3 || in.opcode == 4 || in.opcode == 5 || in.opcode == 8)) {
                    out.error = std::string(vop3_name(in.opcode)) + " is not supported (VOP3 opcode " +
                                std::to_string(in.opcode) + " at dword " + std::to_string(in.offset) + ")";
                    return false;
                }
                uint32_t a = value(in.src[0]);
                uint32_t b = value(in.src[1]);
                uint32_t r = in.opcode == 3   ? m_.fop(129, a, b)
                             : in.opcode == 4 ? m_.fop(131, a, b)
                             : in.opcode == 5 ? m_.fop(131, b, a)
                                              : m_.fop(133, a, b);
                set_v(static_cast<uint32_t>(in.vdst), r);
                break;
            }
            case Enc::Vintrp: {
                if (in.opcode == 0) break; // P1: fixed-function interpolation supplies the attribute
                const uint32_t attr = in.attr;
                const uint32_t var = param_input(attr);
                if (!var) {
                    out.error = "interpolation reads an attribute the vertex stage does not export";
                    return false;
                }
                const uint32_t v4 = m_.typeVec(f32, 4);
                const uint32_t val = m_.load(v4, var);
                uint32_t r = m_.extract(f32, val, in.chan);
                if (in.opcode == 2) { // v_interp_mov_f32 (flat)
                    set_v(static_cast<uint32_t>(in.vdst), r);
                } else if (in.opcode == 1) {
                    set_v(static_cast<uint32_t>(in.vdst), r);
                } else {
                    out.error = std::string(vintrp_name(in.opcode)) + " is not supported (VINTRP "
                                "opcode " + std::to_string(in.opcode) + " at dword " +
                                std::to_string(in.offset) + ")";
                    return false;
                }
                break;
            }
            case Enc::Mimg: {
                if (in.opcode != 32 && in.opcode != 39) {
                    out.error = std::string(mimg_name(in.opcode)) + " is not supported (MIMG opcode " +
                                std::to_string(in.opcode) + " at dword " + std::to_string(in.offset) + ")";
                    return false;
                }
                if (!sampled_var_) {
                    sampled_type_ = m_.typeSampledImage();
                    sampled_var_ = m_.variable(m_.typePtr(0, sampled_type_), 0);
                    m_.binding(sampled_var_, 0, 1);
                }
                uses_texture_ = true;
                const uint32_t coord =
                    m_.construct(m_.typeVec(f32, 2), {vreg(in.vaddr), vreg(in.vaddr + 1)});
                const uint32_t sampled = m_.load(sampled_type_, sampled_var_);
                const uint32_t texel = m_.image_sample(sampled, coord);
                for (uint32_t c = 0; c < 4; c++) {
                    if ((in.dmask >> c) & 1u)
                        set_v(static_cast<uint32_t>(in.vdata + c), m_.extract(f32, texel, c));
                }
                break;
            }
            case Enc::Exp: {
                const uint32_t v4 = m_.typeVec(f32, 4);
                std::array<uint32_t, 4> comps = {zero(), zero(), zero(), zero()};
                for (uint32_t c = 0; c < 4; c++) {
                    if ((in.en >> c) & 1u)
                        comps[c] = value(in.src[c]);
                }
                const uint32_t vec = m_.construct(v4, {comps[0], comps[1], comps[2], comps[3]});
                if (stage_ == GcnStage::Vertex) {
                    if (in.target == 12) {
                        m_.store(pos_out_, vec);
                    } else if (in.target >= 32 && in.target < 48) {
                        auto it = vs_params_.find(in.target - 32);
                        if (it != vs_params_.end())
                            m_.store(it->second, vec);
                        else {
                            out.error = "export of a parameter output that was not declared";
                            return false;
                        }
                    } else {
                        out.error = std::string(exp_name(in.target)) +
                                    " is not supported by the vertex stage (EXP target " +
                                    std::to_string(in.target) + " at dword " +
                                    std::to_string(in.offset) + ")";
                        return false;
                    }
                } else {
                    if (in.target == 0) {
                        m_.store(color_out_, vec);
                    } else {
                        out.error = std::string(exp_name(in.target)) +
                                    " is not supported by the fragment stage (EXP target " +
                                    std::to_string(in.target) + " at dword " +
                                    std::to_string(in.offset) + ")";
                        return false;
                    }
                }
                break;
            }
            case Enc::Smrd: {
                out.error = std::string(smrd_name(in.opcode)) + " is not supported (SMRD opcode " +
                            std::to_string(in.opcode) + " at dword " + std::to_string(in.offset) + ")";
                return false;
            }
            default:
                out.error = std::string("instruction encoding ") + enc_name(in.enc) +
                            " is not supported at dword " + std::to_string(in.offset);
                return false;
        }
    }

    m_.end_function();
    m_.entry(stage_ == GcnStage::Vertex ? 0u : 4u);
    out.uses_texture = uses_texture_;
    out.max_sgpr = out_max_sgpr_;
    out.max_vgpr = out_max_vgpr_;
    return true;
}

} // namespace

GcnTranslation translateGcnProgram(const uint32_t* code, size_t dword_count, GcnStage stage,
                                   const GcnVertexLayout& layout) {
    GcnTranslation out;
    if (!code || dword_count == 0) {
        out.error = "empty shader program";
        return out;
    }
    std::vector<Inst> insts;
    insts.reserve(dword_count);
    size_t at = 0;
    while (at < dword_count) {
        Inst in;
        std::string err;
        decode(code, dword_count, at, in, err);
        if (!err.empty()) {
            out.error = err + " (dword " + std::to_string(at) + ")";
            g_unsupported++;
            return out;
        }
        at += in.length;
        const bool endpgm = in.enc == Enc::Sopp && in.opcode == 1;
        insts.push_back(in);
        if (endpgm) break;
    }
    out.instructions = static_cast<uint32_t>(insts.size());

    Module mod(stage);
    mod.capability(1); // Shader
    mod.memory_model();
    Lowering lowering(mod, stage, layout);
    if (!lowering.run(insts, out)) {
        if (!out.error.empty())
            fprintf(stderr, "[shader] %s: %s\n",
                    stage == GcnStage::Vertex ? "VS" : "PS", out.error.c_str());
        out.spirv.clear();
        g_unsupported++;
        return out;
    }
    out.spirv = mod.build();
    out.ok = true;
    g_translated++;
    (stage == GcnStage::Vertex ? g_last_vs : g_last_ps) = out.spirv;
    return out;
}

uint64_t translatedShaderCount() { return g_translated; }
uint64_t unsupportedOpcodeCount() { return g_unsupported; }

std::vector<uint32_t> lastTranslatedSpirv(GcnStage stage) {
    return stage == GcnStage::Vertex ? g_last_vs : g_last_ps;
}

} // namespace p2gpu
