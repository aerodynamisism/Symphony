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

    if (failures) {
        printf("FAILED: shader_cache (%d failure(s))\n", failures);
        return 1;
    }
    printf("PASS: shader_cache\n");
    return 0;
}
