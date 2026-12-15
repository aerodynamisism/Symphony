/* CB_BLEND0_CONTROL decode: the guest's source-over and additive words, the enable bit,
 * and separate-alpha fields.  The renderer consumes these fields for its Vulkan blend
 * attachment state; a hardcoded SrcAlpha/OneMinusSrcAlpha made additive draws source-over. */
#include "blend_state.hpp"

#include <cstdio>

using namespace p2gpu;

static int failures;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                          \
        }                                                                        \
    } while (0)

int main(void)
{
    /* Source-over word used by the UI: enable, SrcAlpha / OneMinusSrcAlpha, ADD. */
    BlendState over = decodeBlendControl(0x40000504u);
    CHECK(over.enable);
    CHECK(!over.separate_alpha);
    CHECK(over.src_color == BlendFactor::SrcAlpha);
    CHECK(over.dst_color == BlendFactor::OneMinusSrcAlpha);
    CHECK(over.color_op == BlendOp::Add);
    CHECK(over.src_alpha == over.src_color);
    CHECK(over.dst_alpha == over.dst_color);
    CHECK(over.alpha_op == over.color_op);

    /* Additive glow word: enable, SrcAlpha / One, ADD. */
    BlendState add = decodeBlendControl(0x40000104u);
    CHECK(add.enable);
    CHECK(add.src_color == BlendFactor::SrcAlpha);
    CHECK(add.dst_color == BlendFactor::One);
    CHECK(add.color_op == BlendOp::Add);
    CHECK(add.src_alpha == add.src_color);
    CHECK(add.dst_alpha == add.dst_color);

    /* The enable bit is 30, not bit 0 (the low bit of the source factor). */
    CHECK(!decodeBlendControl(0x00000001u).enable);
    CHECK(!decodeBlendControl(0x00000000u).enable);
    CHECK(!decodeBlendControl(0x80000000u).enable);

    /* Separate alpha: alpha fields are independent of color. */
    uint32_t word = (1u << 30) | (1u << 29) | (0u) | (0u << 5) | (0u << 8) |
                    (4u << 16) | (1u << 21) | (5u << 24);
    BlendState sep = decodeBlendControl(word);
    CHECK(sep.enable);
    CHECK(sep.separate_alpha);
    CHECK(sep.src_color == BlendFactor::Zero);
    CHECK(sep.dst_color == BlendFactor::Zero);
    CHECK(sep.color_op == BlendOp::Add);
    CHECK(sep.src_alpha == BlendFactor::SrcAlpha);
    CHECK(sep.alpha_op == BlendOp::Subtract);
    CHECK(sep.dst_alpha == BlendFactor::OneMinusSrcAlpha);

    if (failures) {
        std::fprintf(stderr, "test_blend_state: %d failure(s)\n", failures);
        return 1;
    }
    std::fprintf(stderr, "test_blend_state: ok\n");
    return 0;
}
