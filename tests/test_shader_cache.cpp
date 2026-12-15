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

/* Reads the 16 member offsets out of the module's OpMemberDecorate list. */
static void check_member_offsets(const std::vector<uint32_t>& spirv) {
    int32_t offset[16];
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
            if (member < 16u)
                offset[member] = static_cast<int32_t>(spirv[i + 4]);
        }
        i += count;
    }
    for (uint32_t m = 0; m < 16u; m++) {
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

    if (failures) {
        printf("FAILED: shader_cache (%d failure(s))\n", failures);
        return 1;
    }
    printf("PASS: shader_cache\n");
    return 0;
}
