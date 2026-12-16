/* The vertex user-constant block is per-draw data, not part of the module.
 *
 * The program below is the real transform's shape: a trampoline, four
 * S_BUFFER_LOAD_DWORDX4 from sbase 4 (the V# at SH 0x54), and s_endpgm.  Two
 * translations with different constant values must return the same SPIR-V and
 * compile only the first one.  An offset past the 16-dword block must fail with
 * that offset in the message, not read zero.
 */
#include "shader_translator.hpp"

#include <cstdio>
#include <cstring>

using namespace p2gpu;

static int failures;

static void expect(bool ok, const char* what) {
    if (!ok) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

/* Reads the uniform block's member offsets out of the module's OpMemberDecorate list. */
static void check_member_offsets(const std::vector<uint32_t>& spirv) {
    int32_t offset[kShaderUniformDwords];
    for (int32_t& o : offset) o = -1;
    for (size_t i = 5; i < spirv.size();) {
        const uint32_t count = spirv[i] >> 16; // high 16: word count
        const uint32_t opcode = spirv[i] & 0xFFFFu;
        if (count == 0 || i + count > spirv.size()) {
            printf("FAIL: SPIR-V word %zu = 0x%08x has count %u / %zu words\n", i, spirv[i],
                   count, spirv.size());
            failures++;
            return;
        }
        if (opcode == 72u && count == 5u && spirv[i + 3] == 35u) {
            const uint32_t member = spirv[i + 2];
            if (member < kShaderUniformDwords)
                offset[member] = static_cast<int32_t>(spirv[i + 4]);
        }
        i += count;
    }
    for (uint32_t m = 0; m < kShaderUniformDwords; m++) {
        if (offset[m] != static_cast<int32_t>(m * 4u)) {
            printf("FAIL: constant member %u Offset = %d, want %u\n", m, offset[m], m * 4u);
            failures++;
        }
    }
}

static void check_binding(const std::vector<uint32_t>& spirv, uint32_t binding) {
    bool found = false;
    for (size_t i = 5; i < spirv.size();) {
        const uint32_t count = spirv[i] >> 16;
        const uint32_t opcode = spirv[i] & 0xFFFFu;
        if (count == 0 || i + count > spirv.size()) break;
        if (opcode == 71u && count == 4u && spirv[i + 2] == 33u && spirv[i + 3] == binding)
            found = true;
        i += count;
    }
    if (!found) {
        printf("FAIL: no descriptor Binding %u in the module\n", binding);
        failures++;
    }
}

static uint32_t vop1_mov(uint32_t vdst, uint32_t src) {
    return (0x3Fu << 25) | (1u << 9) | (vdst << 17) | src;
}

static uint32_t* exp_mrt0(uint32_t* p) {
    *p++ = (0x3Eu << 26) | 0xFu; /* exp mrt0, en = f */
    *p++ = 0u | (1u << 8) | (2u << 16) | (3u << 24);
    return p;
}

int main() {
    /* Header, version, S_SWAPPC_B64, four S_BUFFER_LOAD_DWORDX4 s0/s4/s12/s8,
     * s_waitcnt, s_endpgm.  The fetch body is just s_endpgm, so the tail is the
     * whole transform path exercised here. */
    uint32_t vs[] = {0xBEEB03FFu, 0x11u, 0xbe802100u, 0xc2800900u, 0xc2820904u,
                     0xc2860908u, 0xc284090cu, 0xbf8c007fu, 0xbf810000u};
    GcnVertexLayout layout;
    layout.vs_body = {0xbf810000u};
    layout.constants.assign(kUserConstantDwords, 0u);
    const float scale_a = 1.5f;
    const float scale_b = 0.5f;
    memcpy(&layout.constants[0], &scale_a, 4);
    memcpy(&layout.constants[5], &scale_a, 4);

    const uint64_t before = translatedShaderCount();
    const uint64_t hits_before = translatedShaderCacheHits();
    GcnTranslation a = translateGcnProgram(vs, sizeof vs / sizeof vs[0], GcnStage::Vertex, layout);
    expect(a.ok, "first translation succeeds");
    if (!a.ok) {
        printf("first error: %s\n", a.error.c_str());
        return 1;
    }
    expect(a.constant_dword_mask == 0xFFFFu, "all 16 dword offsets are named by the four loads");
    check_member_offsets(a.spirv);
    check_binding(a.spirv, 0u);
    expect(translatedShaderCount() == before + 1, "the first draw compiles one module");

    memcpy(&layout.constants[0], &scale_b, 4);
    memcpy(&layout.constants[5], &scale_b, 4);
    GcnTranslation b = translateGcnProgram(vs, sizeof vs / sizeof vs[0], GcnStage::Vertex, layout);
    expect(b.ok, "second translation with different constants succeeds");
    expect(b.spirv == a.spirv, "constant values do not change the SPIR-V module");
    expect(b.constant_dword_mask == a.constant_dword_mask,
           "the second draw names the same constant offsets");
    expect(translatedShaderCount() == before + 1, "the second draw compiles no new module");
    expect(translatedShaderCacheHits() == hits_before + 1, "the second draw hits the cache");

    uint32_t bad[] = {0xBEEB03FFu, 0x11u, 0xbe802100u, 0xc2800910u, 0xbf810000u};
    GcnTranslation c = translateGcnProgram(bad, sizeof bad / sizeof bad[0], GcnStage::Vertex, layout);
    expect(!c.ok, "an offset past the block fails closed");
    expect(c.error.find("offset 16") != std::string::npos,
           "the refusal names the dword offset");
    expect(c.error.find("16-dword") != std::string::npos,
           "the refusal names the guest user-constant block");

    GcnVertexLayout absent = layout;
    absent.constants.clear();
    GcnTranslation d =
        translateGcnProgram(vs, sizeof vs / sizeof vs[0], GcnStage::Vertex, absent);
    expect(!d.ok, "a constant read with no supplied block fails closed");
    expect(d.error.find("SH 0x54..0x57") != std::string::npos,
           "the refusal names the guest constant window");
    expect(d.error.find("0 dword") != std::string::npos,
           "the refusal names how many dwords were supplied");

    /* Pixel user data: SGPR s0 is SH 0x0c, and it must bind at set 0 binding 2. */
    uint32_t ps[8] = {0xBEEB03FFu, 0x7u, vop1_mov(0, 0)};
    uint32_t* pe = ps + 3;
    pe = exp_mrt0(pe);
    *pe++ = 0xBF810000u; /* s_endpgm */
    GcnVertexLayout ps_layout;
    ps_layout.ps_constants.assign(kUserConstantDwords, 0u);
    const uint64_t ps_before = translatedShaderCount();
    GcnTranslation p1 =
        translateGcnProgram(ps, pe - ps, GcnStage::Fragment, ps_layout);
    expect(p1.ok, "pixel user data translation succeeds");
    if (!p1.ok) {
        printf("pixel error: %s\n", p1.error.c_str());
        return 1;
    }
    expect(p1.ps_constant_dword_mask == 1u, "the pixel module names SGPR s0 (dword 0)");
    expect(p1.constant_dword_mask == 0u, "the pixel module has no vertex constant reads");
    check_member_offsets(p1.spirv);
    check_binding(p1.spirv, 2u);
    expect(translatedShaderCount() == ps_before + 1, "the first pixel draw compiles one module");

    const float ps_value = 0.5f;
    memcpy(&ps_layout.ps_constants[0], &ps_value, 4);
    GcnTranslation p2 =
        translateGcnProgram(ps, pe - ps, GcnStage::Fragment, ps_layout);
    expect(p2.ok, "the second pixel constant set translates");
    expect(p2.spirv == p1.spirv, "pixel constant values do not change the SPIR-V");
    expect(translatedShaderCount() == ps_before + 1, "the second pixel draw reuses the module");

    /* A different pixel program with no block reaches the specific refusal path. */
    uint32_t ps_uncached[9] = {0xBEEB03FFu, 0x7u, 0xBF800000u, vop1_mov(0, 0)};
    uint32_t* ue = ps_uncached + 4;
    ue = exp_mrt0(ue);
    *ue++ = 0xBF810000u;
    GcnVertexLayout ps_absent;
    GcnTranslation e =
        translateGcnProgram(ps_uncached, ue - ps_uncached, GcnStage::Fragment, ps_absent);
    expect(!e.ok, "a pixel SGPR read with no block fails closed");
    expect(e.error.find("pixel user data SGPR s0") != std::string::npos,
           "the pixel refusal names the SGPR");
    expect(e.error.find("SH 0x0c") != std::string::npos,
           "the pixel refusal names SH 0x0c");

    /* Pixel scalar loads and multiple image windows: two S_LOAD_DWORDX8, an
     * S_LOAD_DWORDX4 for a V# and an S_BUFFER_LOAD_DWORDX4 through it, then
     * three IMAGE_SAMPLE instructions with different srsrc T# windows. */
    uint32_t s8_a = (0xC0u << 24) | (3u << 22) | (16u << 15) | (1u << 9) | (1u << 8) | 0u;
    uint32_t s8_b = (0xC0u << 24) | (3u << 22) | (24u << 15) | (1u << 9) | (1u << 8) | 8u;
    uint32_t s4_v = (0xC0u << 24) | (2u << 22) | (0u << 15) | (1u << 9) | (1u << 8) | 16u;
    uint32_t sbuf = (0xC0u << 24) | (10u << 22) | (36u << 15) | (0u << 9) | (1u << 8) | 12u;
    auto mimg = [](uint32_t srsrc, uint32_t ssamp, uint32_t vdata, uint32_t dmask) {
        const uint64_t q = (0x3Cull << 26) | (32ull << 18) |
                           (static_cast<uint64_t>(dmask) << 8) |
                           (static_cast<uint64_t>(vdata) << 40) |
                           (static_cast<uint64_t>(srsrc) << 48) |
                           (static_cast<uint64_t>(ssamp) << 53);
        return q;
    };
    uint32_t ps_scalar[64] = {0xBEEB03FFu, 0x7u, s8_a, s8_b, s4_v, sbuf, 0xBF8C007Fu};
    uint32_t* sp = ps_scalar + 7;
    const uint64_t m0 = mimg(1u, 3u, 0u, 1u);
    const uint64_t m1 = mimg(4u, 3u, 0u, 1u);
    const uint64_t m2 = mimg(6u, 3u, 0u, 1u);
    *sp++ = static_cast<uint32_t>(m0);
    *sp++ = static_cast<uint32_t>(m0 >> 32);
    *sp++ = static_cast<uint32_t>(m1);
    *sp++ = static_cast<uint32_t>(m1 >> 32);
    *sp++ = static_cast<uint32_t>(m2);
    *sp++ = static_cast<uint32_t>(m2 >> 32);
    sp = exp_mrt0(sp);
    *sp++ = 0xBF810000u;
    GcnVertexLayout scalar_layout;
    scalar_layout.ps_constants.assign(kShaderUniformDwords, 0u);
    GcnTranslation s1 =
        translateGcnProgram(ps_scalar, sp - ps_scalar, GcnStage::Fragment, scalar_layout);
    expect(s1.ok, "pixel scalar-load and multi-image translation succeeds");
    if (!s1.ok) {
        printf("scalar error: %s\n", s1.error.c_str());
        return 1;
    }
    expect(s1.scalar_loads.size() == 4u, "four scalar loads are recorded");
    if (s1.scalar_loads.size() == 4u) {
        expect(s1.scalar_loads[0].slot == 16u && s1.scalar_loads[0].dst_sgpr == 16u &&
                   s1.scalar_loads[0].count == 8u && !s1.scalar_loads[0].buffer,
               "S_LOAD_DWORDX8 s16 at pair 1 is one 8-dword load into slots 16..23");
        expect(s1.scalar_loads[1].slot == 24u && s1.scalar_loads[1].dst_sgpr == 24u &&
                   s1.scalar_loads[1].offset == 8u && s1.scalar_loads[1].count == 8u,
               "second S_LOAD_DWORDX8 s24 uses offset 8 and slots 24..31");
        expect(s1.scalar_loads[2].slot == 32u && s1.scalar_loads[2].dst_sgpr == 0u &&
                   s1.scalar_loads[2].count == 4u && !s1.scalar_loads[2].buffer,
               "S_LOAD_DWORDX4 s0 uses slots 32..35");
        expect(s1.scalar_loads[3].slot == 36u && s1.scalar_loads[3].dst_sgpr == 36u &&
                   s1.scalar_loads[3].offset == 12u && s1.scalar_loads[3].count == 4u &&
                   s1.scalar_loads[3].buffer,
               "S_BUFFER_LOAD_DWORDX4 through V# s0 uses slots 36..39");
    }
    expect(s1.ps_uniform_dwords == 40u, "uniform block needs 40 dwords");
    expect(s1.images.size() == 3u, "three distinct T#/S# windows are recorded");
    if (s1.images.size() == 3u) {
        expect(s1.images[0].binding == 1u && s1.images[0].srsrc == 1u &&
                   s1.images[0].t_slots[0] == 4 && s1.images[0].s_slots[0] == 12,
               "first image binds slot 1 from user data s4..s11 and s12..s15");
        expect(s1.images[1].binding == 3u && s1.images[1].srsrc == 4u &&
                   s1.images[1].t_slots[0] == 16 && s1.images[1].s_slots[0] == 12,
               "second image binds slot 3 and reads T# slots 16..23 from S_LOAD_DWORDX8");
        expect(s1.images[2].binding == 4u && s1.images[2].srsrc == 6u &&
                   s1.images[2].t_slots[7] == 31,
               "third image binds slot 4 and reads T# slots 24..31");
    }
    check_member_offsets(s1.spirv);
    check_binding(s1.spirv, 1u);
    check_binding(s1.spirv, 2u);
    check_binding(s1.spirv, 3u);
    check_binding(s1.spirv, 4u);
    const uint64_t s_before = translatedShaderCount();
    const uint64_t s_hits = translatedShaderCacheHits();
    scalar_layout.ps_constants[16] = 0x12345678u;
    GcnTranslation s2 =
        translateGcnProgram(ps_scalar, sp - ps_scalar, GcnStage::Fragment, scalar_layout);
    expect(s2.ok && s2.spirv == s1.spirv, "scalar values do not change the module");
    expect(translatedShaderCount() == s_before && translatedShaderCacheHits() == s_hits + 1,
           "second scalar draw hits the module cache");
    GcnVertexLayout scalar_short;
    scalar_short.ps_constants.assign(kUserConstantDwords, 0u);
    GcnTranslation s3 =
        translateGcnProgram(ps_scalar, sp - ps_scalar, GcnStage::Fragment, scalar_short);
    expect(!s3.ok && s3.error.find("pixel user constants") != std::string::npos,
           "scalar loads without enough uniform slots fail closed");

    if (failures) {
        printf("FAILED: shader_cache (%d failure(s))\n", failures);
        return 1;
    }
    printf("PASS: shader_cache\n");
    return 0;
}
