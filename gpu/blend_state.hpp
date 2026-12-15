/* CB_BLEND0_CONTROL decode.
 *
 * The Liverpool blend-control word uses the shadPS4/GCN field layout
 * (third_party/refs/shadPS4/src/video_core/amdgpu/regs_color.h): 5-bit
 * source factor, 3-bit color op, 5-bit destination factor, padding,
 * then the alpha fields, separate-alpha flag and the enable bit.
 * When separate_alpha_blend is clear the alpha factors and op are the
 * color ones (shadPS4 vk_graphics_pipeline.cpp:304-316).
 */
#pragma once

#include <cstdint>

namespace p2gpu {

enum class BlendFactor : uint32_t {
    Zero = 0,
    One = 1,
    SrcColor = 2,
    OneMinusSrcColor = 3,
    SrcAlpha = 4,
    OneMinusSrcAlpha = 5,
    DstAlpha = 6,
    OneMinusDstAlpha = 7,
    DstColor = 8,
    OneMinusDstColor = 9,
    SrcAlphaSaturate = 10,
    ConstantColor = 13,
    OneMinusConstantColor = 14,
    Src1Color = 15,
    InvSrc1Color = 16,
    Src1Alpha = 17,
    InvSrc1Alpha = 18,
    ConstantAlpha = 19,
    OneMinusConstantAlpha = 20,
};

enum class BlendOp : uint32_t {
    Add = 0,
    Subtract = 1,
    Min = 2,
    Max = 3,
    ReverseSubtract = 4,
};

struct BlendState {
    bool enable = false;
    bool separate_alpha = false;
    BlendFactor src_color = BlendFactor::One;
    BlendFactor dst_color = BlendFactor::Zero;
    BlendOp color_op = BlendOp::Add;
    BlendFactor src_alpha = BlendFactor::One;
    BlendFactor dst_alpha = BlendFactor::Zero;
    BlendOp alpha_op = BlendOp::Add;
};

inline BlendState decodeBlendControl(uint32_t word)
{
    BlendState s;
    s.enable = ((word >> 30) & 1u) != 0u;
    s.separate_alpha = ((word >> 29) & 1u) != 0u;
    s.src_color = static_cast<BlendFactor>(word & 0x1Fu);
    s.color_op = static_cast<BlendOp>((word >> 5) & 0x7u);
    s.dst_color = static_cast<BlendFactor>((word >> 8) & 0x1Fu);
    if (s.separate_alpha) {
        s.src_alpha = static_cast<BlendFactor>((word >> 16) & 0x1Fu);
        s.alpha_op = static_cast<BlendOp>((word >> 21) & 0x7u);
        s.dst_alpha = static_cast<BlendFactor>((word >> 24) & 0x1Fu);
    } else {
        s.src_alpha = s.src_color;
        s.alpha_op = s.color_op;
        s.dst_alpha = s.dst_color;
    }
    return s;
}

} // namespace p2gpu
