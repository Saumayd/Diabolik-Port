#pragma once

#include "vitarecomp/arm_context.hpp"
#include "vitarecomp/guest_memory.hpp"

#include <bit>
#include <cmath>
#include <cstdint>

namespace vitarecomp {

// Expands VFPv3 8-bit immediate into float or double bit-pattern.
[[nodiscard]] inline float vfp_expand_imm32(std::uint32_t imm8) noexcept {
    const std::uint32_t sign = (imm8 >> 7u) & 1u;
    const std::uint32_t exp_top = (~(imm8 >> 6u)) & 1u;
    const std::uint32_t exp_rep = ((imm8 >> 6u) & 1u) ? 0x1Fu : 0x00u;
    const std::uint32_t exp = (exp_top << 7u) | (exp_rep << 2u) | ((imm8 >> 4u) & 3u);
    const std::uint32_t frac = (imm8 & 0xFu) << 19u;
    const std::uint32_t bits = (sign << 31u) | (exp << 23u) | frac;
    return std::bit_cast<float>(bits);
}

[[nodiscard]] inline double vfp_expand_imm64(std::uint32_t imm8) noexcept {
    const std::uint64_t sign = (imm8 >> 7u) & 1ull;
    const std::uint64_t exp_top = (~(imm8 >> 6u)) & 1ull;
    const std::uint64_t exp_rep = ((imm8 >> 6u) & 1u) ? 0xFFull : 0x00ull;
    const std::uint64_t exp = (exp_top << 10u) | (exp_rep << 2u) | ((imm8 >> 4u) & 3ull);
    const std::uint64_t frac = static_cast<std::uint64_t>(imm8 & 0xFu) << 48u;
    const std::uint64_t bits = (sign << 63u) | (exp << 52u) | frac;
    return std::bit_cast<double>(bits);
}

inline void vfp_cmp_f32(ArmContext &ctx, float a, float b) noexcept {
    ctx.fpscr &= 0x0FFFFFFFu;
    if (std::isnan(a) || std::isnan(b)) {
        ctx.fpscr |= 0x30000000u; // N=0, Z=0, C=1, V=1
    } else if (a == b) {
        ctx.fpscr |= 0x60000000u; // N=0, Z=1, C=1, V=0
    } else if (a < b) {
        ctx.fpscr |= 0x80000000u; // N=1, Z=0, C=0, V=0
    } else {
        ctx.fpscr |= 0x20000000u; // N=0, Z=0, C=1, V=0
    }
}

inline void vfp_cmp_f64(ArmContext &ctx, double a, double b) noexcept {
    ctx.fpscr &= 0x0FFFFFFFu;
    if (std::isnan(a) || std::isnan(b)) {
        ctx.fpscr |= 0x30000000u;
    } else if (a == b) {
        ctx.fpscr |= 0x60000000u;
    } else if (a < b) {
        ctx.fpscr |= 0x80000000u;
    } else {
        ctx.fpscr |= 0x20000000u;
    }
}

// Handles VCVT encodings across F32/F64 and S32/U32.
inline void vfp_exec_cvt(ArmContext &ctx, bool is_double, std::uint8_t cvt_op, bool bit7, bool to_zero,
    std::uint8_t rd, std::uint8_t rm) noexcept {
    (void)to_zero;
    // Note: in ARMv7 VCVT:
    // opc2==7: F32 <-> F64 (sz bit == is_double: 1 means F64->F32, 0 means F32->F64)
    // opc2==8: int -> float (bit7=1 signed, bit7=0 unsigned; dest is Dd or Sd)
    // opc2==12: float -> u32 (dest is Sd)
    // opc2==13: float -> s32 (dest is Sd)
    if (cvt_op == 7u) {
        if (is_double) {
            ctx.vfp.s[rd] = static_cast<float>(ctx.vfp.dp[rm]);
        } else {
            ctx.vfp.dp[rd] = static_cast<double>(ctx.vfp.s[rm]);
        }
    } else if (cvt_op == 8u) {
        if (is_double) {
            ctx.vfp.dp[rd] = bit7 ? static_cast<double>(static_cast<std::int32_t>(ctx.vfp.u32[rm]))
                                  : static_cast<double>(ctx.vfp.u32[rm]);
        } else {
            ctx.vfp.s[rd] = bit7 ? static_cast<float>(static_cast<std::int32_t>(ctx.vfp.u32[rm]))
                                 : static_cast<float>(ctx.vfp.u32[rm]);
        }
    } else if (cvt_op == 12u) {
        const double val = is_double ? ctx.vfp.dp[rm] : static_cast<double>(ctx.vfp.s[rm]);
        ctx.vfp.u32[rd] = val <= 0.0 ? 0u : static_cast<std::uint32_t>(val);
    } else if (cvt_op == 13u) {
        const double val = is_double ? ctx.vfp.dp[rm] : static_cast<double>(ctx.vfp.s[rm]);
        ctx.vfp.u32[rd] = static_cast<std::uint32_t>(static_cast<std::int32_t>(val));
    }
}

void exec_neon(ArmContext &ctx, GuestMemory::AotFastView &mem, std::uint32_t raw);

} // namespace vitarecomp
