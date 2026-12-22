#include "vitarecomp/vfp_neon.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <cstdlib>
#include <unordered_set>

namespace vitarecomp {

namespace {
bool neon_trace_enabled() {
    static const bool enabled = std::getenv("DIABOLIK_TRACE") != nullptr;
    return enabled;
}

std::uint32_t neon_expand_imm32(std::uint32_t cmode, std::uint32_t op, std::uint32_t imm8) noexcept {
    if ((cmode & 0xEu) == 0x0u) {
        return imm8;
    }
    if ((cmode & 0xEu) == 0x2u) {
        return imm8 << 8u;
    }
    if ((cmode & 0xEu) == 0x4u) {
        return imm8 << 16u;
    }
    if ((cmode & 0xEu) == 0x6u) {
        return imm8 << 24u;
    }
    if ((cmode & 0xEu) == 0x8u) {
        return (imm8 << 16u) | imm8;
    }
    if ((cmode & 0xEu) == 0xAu) {
        return (imm8 << 24u) | (imm8 << 8u);
    }
    if (cmode == 0xCu) {
        return (imm8 << 8u) | 0xFFu;
    }
    if (cmode == 0xDu) {
        return (imm8 << 16u) | 0xFFFFu;
    }
    if (cmode == 0xEu && op == 0u) {
        return (imm8 << 24u) | (imm8 << 16u) | (imm8 << 8u) | imm8;
    }
    if (cmode == 0xFu && op == 0u) {
        return std::bit_cast<std::uint32_t>(vfp_expand_imm32(imm8));
    }
    return imm8;
}

inline std::uint8_t get_lane8(const ArmContext &ctx, std::uint32_t d_reg, std::uint32_t lane) noexcept {
    const std::uint32_t word = ctx.vfp.u32[((d_reg & 31u) * 2u + (lane >> 2u)) & 63u];
    return static_cast<std::uint8_t>((word >> ((lane & 3u) * 8u)) & 0xFFu);
}

inline void set_lane8(ArmContext &ctx, std::uint32_t d_reg, std::uint32_t lane, std::uint8_t val) noexcept {
    std::uint32_t &word = ctx.vfp.u32[((d_reg & 31u) * 2u + (lane >> 2u)) & 63u];
    const std::uint32_t shift = (lane & 3u) * 8u;
    word = (word & ~(0xFFu << shift)) | (static_cast<std::uint32_t>(val) << shift);
}

inline std::uint16_t get_lane16(const ArmContext &ctx, std::uint32_t d_reg, std::uint32_t lane) noexcept {
    const std::uint32_t word = ctx.vfp.u32[((d_reg & 31u) * 2u + (lane >> 1u)) & 63u];
    return static_cast<std::uint16_t>((word >> ((lane & 1u) * 16u)) & 0xFFFFu);
}

inline void set_lane16(ArmContext &ctx, std::uint32_t d_reg, std::uint32_t lane, std::uint16_t val) noexcept {
    std::uint32_t &word = ctx.vfp.u32[((d_reg & 31u) * 2u + (lane >> 1u)) & 63u];
    const std::uint32_t shift = (lane & 1u) * 16u;
    word = (word & ~(0xFFFFu << shift)) | (static_cast<std::uint32_t>(val) << shift);
}

inline void store_lane8_elem(ArmContext &ctx, std::uint32_t d_base, std::uint32_t elem, std::uint8_t v) noexcept {
    set_lane8(ctx, d_base + (elem >> 3u), elem & 7u, v);
}

inline std::uint8_t load_lane8_elem(const ArmContext &ctx, std::uint32_t d_base, std::uint32_t elem) noexcept {
    return get_lane8(ctx, d_base + (elem >> 3u), elem & 7u);
}

inline void store_lane16_elem(ArmContext &ctx, std::uint32_t d_base, std::uint32_t elem, std::uint16_t v) noexcept {
    set_lane16(ctx, d_base + (elem >> 2u), elem & 3u, v);
}

inline std::uint16_t load_lane16_elem(const ArmContext &ctx, std::uint32_t d_base, std::uint32_t elem) noexcept {
    return get_lane16(ctx, d_base + (elem >> 2u), elem & 3u);
}

bool exec_neon_shift_imm(ArmContext &ctx, std::uint32_t raw, bool u_bit, std::uint8_t vd,
                         std::uint8_t vm, bool q, std::uint32_t d_count, std::uint32_t opc_low) noexcept {
    const bool l_bit = ((raw >> 7u) & 1u) != 0u;
    const std::uint32_t imm6 = (raw >> 16u) & 0x3Fu;
    std::uint32_t esize = 0u;
    std::uint32_t shift_l = 0u;
    std::uint32_t shift_r = 0u;
    if (l_bit) {
        esize = 64u;
        shift_l = imm6;
        shift_r = 64u - imm6;
    } else if ((imm6 & 0x20u) != 0u) {
        esize = 32u;
        shift_l = imm6 - 32u;
        shift_r = 64u - imm6;
    } else if ((imm6 & 0x10u) != 0u) {
        esize = 16u;
        shift_l = imm6 - 16u;
        shift_r = 32u - imm6;
    } else if ((imm6 & 0x08u) != 0u) {
        esize = 8u;
        shift_l = imm6 - 8u;
        shift_r = 16u - imm6;
    } else {
        return false;
    }

    // VSHR (0), VSRA (1), VRSHR (2), VSRI (4, U=1), VSHL (5, U=0), VSLI (5, U=1)
    if (opc_low <= 2u || (opc_low == 4u && u_bit) || opc_low == 5u) {
        const std::uint32_t elems = (d_count * 64u) / esize;
        for (std::uint32_t e = 0; e < elems; ++e) {
            if (esize == 64u) {
                const std::uint64_t src = ctx.vfp.d[(vm + e) & 31u];
                const std::uint64_t dst = ctx.vfp.d[(vd + e) & 31u];
                std::uint64_t res = 0ull;
                if (opc_low <= 2u) {
                    const std::uint64_t r = (shift_r >= 64u)
                        ? (u_bit ? 0ull : static_cast<std::uint64_t>(static_cast<std::int64_t>(src) >> 63))
                        : (u_bit ? (src >> shift_r) : static_cast<std::uint64_t>(static_cast<std::int64_t>(src) >> shift_r));
                    if (opc_low == 0u) res = r;
                    else if (opc_low == 1u) res = dst + r;
                    else {
                        const bool round_bit = (shift_r > 0u && shift_r <= 64u) && (((src >> (shift_r - 1u)) & 1ull) != 0ull);
                        res = r + (round_bit ? 1ull : 0ull);
                    }
                } else if (opc_low == 4u) {
                    const std::uint64_t keep_mask = (shift_r >= 64u) ? 0ull : (~0ull << (64u - shift_r));
                    const std::uint64_t shifted = (shift_r >= 64u) ? 0ull : (src >> shift_r);
                    res = (dst & keep_mask) | shifted;
                } else if (!u_bit) {
                    res = (shift_l >= 64u) ? 0ull : (src << shift_l);
                } else {
                    const std::uint64_t keep_mask = (shift_l >= 64u) ? ~0ull : ((1ull << shift_l) - 1ull);
                    const std::uint64_t shifted = (shift_l >= 64u) ? 0ull : (src << shift_l);
                    res = (dst & keep_mask) | shifted;
                }
                ctx.vfp.d[(vd + e) & 31u] = res;
            } else if (esize == 32u) {
                const std::uint32_t src = ctx.vfp.u32[(vm * 2u + e) & 63u];
                const std::uint32_t dst = ctx.vfp.u32[(vd * 2u + e) & 63u];
                std::uint32_t res = 0u;
                if (opc_low <= 2u) {
                    const std::uint32_t r = (shift_r >= 32u)
                        ? (u_bit ? 0u : static_cast<std::uint32_t>(static_cast<std::int32_t>(src) >> 31))
                        : (u_bit ? (src >> shift_r) : static_cast<std::uint32_t>(static_cast<std::int32_t>(src) >> shift_r));
                    if (opc_low == 0u) res = r;
                    else if (opc_low == 1u) res = dst + r;
                    else {
                        const bool rb = (shift_r > 0u && shift_r <= 32u) && (((src >> (shift_r - 1u)) & 1u) != 0u);
                        res = r + (rb ? 1u : 0u);
                    }
                } else if (opc_low == 4u) {
                    const std::uint32_t km = (shift_r >= 32u) ? 0u : (~0u << (32u - shift_r));
                    const std::uint32_t sh = (shift_r >= 32u) ? 0u : (src >> shift_r);
                    res = (dst & km) | sh;
                } else if (!u_bit) {
                    res = (shift_l >= 32u) ? 0u : (src << shift_l);
                } else {
                    const std::uint32_t km = (shift_l >= 32u) ? ~0u : ((1u << shift_l) - 1u);
                    const std::uint32_t sh = (shift_l >= 32u) ? 0u : (src << shift_l);
                    res = (dst & km) | sh;
                }
                ctx.vfp.u32[(vd * 2u + e) & 63u] = res;
            } else if (esize == 16u) {
                const std::uint16_t src = load_lane16_elem(ctx, vm, e);
                const std::uint16_t dst = load_lane16_elem(ctx, vd, e);
                std::uint16_t res = 0u;
                if (opc_low <= 2u) {
                    const std::uint16_t r = (shift_r >= 16u)
                        ? (u_bit ? static_cast<std::uint16_t>(0) : static_cast<std::uint16_t>(static_cast<std::int16_t>(src) >> 15))
                        : (u_bit ? static_cast<std::uint16_t>(src >> shift_r)
                                 : static_cast<std::uint16_t>(static_cast<std::int16_t>(src) >> shift_r));
                    if (opc_low == 0u) res = r;
                    else if (opc_low == 1u) res = static_cast<std::uint16_t>(dst + r);
                    else {
                        const bool rb = (shift_r > 0u && shift_r <= 16u) && (((src >> (shift_r - 1u)) & 1u) != 0u);
                        res = static_cast<std::uint16_t>(r + (rb ? 1u : 0u));
                    }
                } else if (opc_low == 4u) {
                    const std::uint16_t km = (shift_r >= 16u) ? 0u : static_cast<std::uint16_t>(0xFFFFu << (16u - shift_r));
                    const std::uint16_t sh = (shift_r >= 16u) ? 0u : static_cast<std::uint16_t>(src >> shift_r);
                    res = static_cast<std::uint16_t>((dst & km) | sh);
                } else if (!u_bit) {
                    res = (shift_l >= 16u) ? 0u : static_cast<std::uint16_t>(src << shift_l);
                } else {
                    const std::uint16_t km = (shift_l >= 16u) ? 0xFFFFu : static_cast<std::uint16_t>((1u << shift_l) - 1u);
                    const std::uint16_t sh = (shift_l >= 16u) ? 0u : static_cast<std::uint16_t>(src << shift_l);
                    res = static_cast<std::uint16_t>((dst & km) | sh);
                }
                store_lane16_elem(ctx, vd, e, res);
            } else {
                const std::uint8_t src = load_lane8_elem(ctx, vm, e);
                const std::uint8_t dst = load_lane8_elem(ctx, vd, e);
                std::uint8_t res = 0u;
                if (opc_low <= 2u) {
                    const std::uint8_t r = (shift_r >= 8u)
                        ? (u_bit ? static_cast<std::uint8_t>(0) : static_cast<std::uint8_t>(static_cast<std::int8_t>(src) >> 7))
                        : (u_bit ? static_cast<std::uint8_t>(src >> shift_r)
                                 : static_cast<std::uint8_t>(static_cast<std::int8_t>(src) >> shift_r));
                    if (opc_low == 0u) res = r;
                    else if (opc_low == 1u) res = static_cast<std::uint8_t>(dst + r);
                    else {
                        const bool rb = (shift_r > 0u && shift_r <= 8u) && (((src >> (shift_r - 1u)) & 1u) != 0u);
                        res = static_cast<std::uint8_t>(r + (rb ? 1u : 0u));
                    }
                } else if (opc_low == 4u) {
                    const std::uint8_t km = (shift_r >= 8u) ? 0u : static_cast<std::uint8_t>(0xFFu << (8u - shift_r));
                    const std::uint8_t sh = (shift_r >= 8u) ? 0u : static_cast<std::uint8_t>(src >> shift_r);
                    res = static_cast<std::uint8_t>((dst & km) | sh);
                } else if (!u_bit) {
                    res = (shift_l >= 8u) ? 0u : static_cast<std::uint8_t>(src << shift_l);
                } else {
                    const std::uint8_t km = (shift_l >= 8u) ? 0xFFu : static_cast<std::uint8_t>((1u << shift_l) - 1u);
                    const std::uint8_t sh = (shift_l >= 8u) ? 0u : static_cast<std::uint8_t>(src << shift_l);
                    res = static_cast<std::uint8_t>((dst & km) | sh);
                }
                store_lane8_elem(ctx, vd, e, res);
            }
        }
        return true;
    }

    // VSHRN / VRSHRN (opc_low == 8, U == 0, L == 0; bit 6 = R)
    if (!u_bit && !l_bit && opc_low == 8u) {
        const std::uint32_t r_inc = q ? (1u << (shift_r - 1u)) : 0u;
        if (esize == 8u) {
            for (std::uint32_t e = 0; e < 8u; ++e) {
                const std::uint32_t src = load_lane16_elem(ctx, vm, e);
                store_lane8_elem(ctx, vd, e, static_cast<std::uint8_t>((src + r_inc) >> shift_r));
            }
        } else if (esize == 16u) {
            for (std::uint32_t e = 0; e < 4u; ++e) {
                const std::uint32_t src = ctx.vfp.u32[(vm * 2u + e) & 63u];
                store_lane16_elem(ctx, vd, e, static_cast<std::uint16_t>((src + r_inc) >> shift_r));
            }
        } else if (esize == 32u) {
            for (std::uint32_t e = 0; e < 2u; ++e) {
                const std::uint64_t src = ctx.vfp.d[(vm + e) & 31u];
                const std::uint64_t round64 = q ? (1ull << (shift_r - 1u)) : 0ull;
                ctx.vfp.u32[(vd * 2u + e) & 63u] = static_cast<std::uint32_t>((src + round64) >> shift_r);
            }
        }
        return true;
    }

    // VMOVL / VSHLL (opc_low == 0xA, L == 0)
    if (!l_bit && opc_low == 0xAu) {
        if (esize == 8u) {
            for (std::uint32_t e = 0; e < 8u; ++e) {
                const std::uint8_t s = load_lane8_elem(ctx, vm, e);
                const std::uint16_t ext = u_bit ? static_cast<std::uint16_t>(s)
                                                : static_cast<std::uint16_t>(static_cast<std::int16_t>(static_cast<std::int8_t>(s)));
                store_lane16_elem(ctx, vd, e, static_cast<std::uint16_t>(ext << shift_l));
            }
        } else if (esize == 16u) {
            for (std::uint32_t e = 0; e < 4u; ++e) {
                const std::uint16_t s = load_lane16_elem(ctx, vm, e);
                const std::uint32_t ext = u_bit ? static_cast<std::uint32_t>(s)
                                                : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(s)));
                ctx.vfp.u32[(vd * 2u + e) & 63u] = ext << shift_l;
            }
        } else if (esize == 32u) {
            for (std::uint32_t e = 0; e < 2u; ++e) {
                const std::uint32_t s = ctx.vfp.u32[(vm * 2u + e) & 63u];
                const std::uint64_t ext = u_bit ? static_cast<std::uint64_t>(s)
                                                : static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(s)));
                ctx.vfp.d[(vd + e) & 31u] = ext << shift_l;
            }
        }
        return true;
    }

    return false;
}

bool exec_neon_misc2(ArmContext &ctx, std::uint32_t raw, bool u_bit, std::uint8_t vd,
                     bool /*q*/, std::uint32_t d_count) noexcept {
    // VEXT (U=0, b23=1, sz=3, bit4=0): byte extract from concatenated [Vn : Vm]
    if (!u_bit) {
        const std::uint8_t vn = static_cast<std::uint8_t>((((raw >> 7u) & 1u) << 4u) | ((raw >> 16u) & 0xFu));
        const std::uint8_t vm = static_cast<std::uint8_t>((((raw >> 5u) & 1u) << 4u) | (raw & 0xFu));
        const std::uint32_t imm4 = (raw >> 8u) & 0xFu;
        const std::uint32_t bytes = d_count * 8u;
        std::uint8_t buf[32]{};
        for (std::uint32_t d = 0; d < d_count; ++d) {
            const std::uint64_t lo = ctx.vfp.d[(vn + d) & 31u];
            const std::uint64_t hi = ctx.vfp.d[(vm + d) & 31u];
            for (std::uint32_t b = 0; b < 8u; ++b) {
                buf[d * 8u + b] = static_cast<std::uint8_t>((lo >> (b * 8u)) & 0xFFu);
                buf[bytes + d * 8u + b] = static_cast<std::uint8_t>((hi >> (b * 8u)) & 0xFFu);
            }
        }
        for (std::uint32_t d = 0; d < d_count; ++d) {
            std::uint64_t out = 0ull;
            for (std::uint32_t b = 0; b < 8u; ++b) {
                out |= static_cast<std::uint64_t>(buf[(imm4 + d * 8u + b) % (bytes * 2u)]) << (b * 8u);
            }
            ctx.vfp.d[(vd + d) & 31u] = out;
        }
        return true;
    }

    const std::uint32_t esize_sel = (raw >> 18u) & 3u;
    const std::uint32_t op1 = (raw >> 16u) & 3u;
    const std::uint32_t op2 = (raw >> 7u) & 0x1Fu;
    const std::uint8_t vm = static_cast<std::uint8_t>((((raw >> 5u) & 1u) << 4u) | (raw & 0xFu));

    // VDUP.32/.16/.8 from scalar lane of Dm (U=1, op1 != .., opc == 0xC)
    if (u_bit && ((raw >> 8u) & 0xFu) == 0xCu) {
        const std::uint32_t imm4 = (raw >> 16u) & 0xFu;
        if ((imm4 & 7u) == 4u) {
            const auto lane = static_cast<unsigned>(imm4 >> 3u);
            const std::uint32_t value = ctx.vfp.u32[(vm * 2u + lane) & 63u];
            for (std::uint32_t i = 0; i < d_count * 2u; ++i) {
                ctx.vfp.u32[(vd * 2u + i) & 63u] = value;
            }
            return true;
        }
        if ((imm4 & 3u) == 2u) {
            const std::uint16_t v = get_lane16(ctx, vm, imm4 >> 2u);
            const std::uint32_t val32 = (static_cast<std::uint32_t>(v) << 16u) | v;
            for (std::uint32_t i = 0; i < d_count * 2u; ++i) {
                ctx.vfp.u32[(vd * 2u + i) & 63u] = val32;
            }
            return true;
        }
        if ((imm4 & 1u) == 1u) {
            const std::uint8_t v = get_lane8(ctx, vm, imm4 >> 1u);
            const std::uint32_t val32 = static_cast<std::uint32_t>(v) * 0x01010101u;
            for (std::uint32_t i = 0; i < d_count * 2u; ++i) {
                ctx.vfp.u32[(vd * 2u + i) & 63u] = val32;
            }
            return true;
        }
    }

    if (op1 == 0u) {
        if (u_bit && op2 == 0u) {
            // VREV64 within each D register
            for (std::uint32_t d = 0; d < d_count; ++d) {
                const std::uint64_t s = ctx.vfp.d[(vm + d) & 31u];
                std::uint64_t r = s;
                if (esize_sel == 2u) {
                    r = (s >> 32u) | (s << 32u);
                } else if (esize_sel == 1u) {
                    r = ((s & 0xFFFF000000000000ull) >> 48u) |
                        ((s & 0x0000FFFF00000000ull) >> 16u) |
                        ((s & 0x00000000FFFF0000ull) << 16u) |
                        ((s & 0x000000000000FFFFull) << 48u);
                } else if (esize_sel == 0u) {
                    r = 0ull;
                    for (int b = 0; b < 8; ++b) {
                        r |= ((s >> (b * 8)) & 0xFFull) << ((7 - b) * 8);
                    }
                }
                ctx.vfp.d[(vd + d) & 31u] = r;
            }
            return true;
        }
        if (u_bit && op2 == 0x0Bu) {
            // VMVN
            for (std::uint32_t d = 0; d < d_count; ++d) {
                ctx.vfp.d[(vd + d) & 31u] = ~ctx.vfp.d[(vm + d) & 31u];
            }
            return true;
        }
    } else if (op1 == 1u && (op2 >> 4u) == 0u) {
        const bool is_float = ((op2 >> 3u) & 1u) != 0u;
        const std::uint32_t op = op2 & 7u;
        if (u_bit && (op <= 4u || op == 6u || op == 7u)) {
            if (is_float && esize_sel == 2u) {
                for (std::uint32_t i = 0; i < d_count * 2u; ++i) {
                    const float x = ctx.vfp.s[(vm * 2u + i) & 63u];
                    const std::uint32_t dst_idx = (vd * 2u + i) & 63u;
                    if (op == 0u) ctx.vfp.u32[dst_idx] = (x > 0.0f) ? UINT32_MAX : 0u;
                    else if (op == 1u) ctx.vfp.u32[dst_idx] = (x >= 0.0f) ? UINT32_MAX : 0u;
                    else if (op == 2u) ctx.vfp.u32[dst_idx] = (x == 0.0f) ? UINT32_MAX : 0u;
                    else if (op == 3u) ctx.vfp.u32[dst_idx] = (x <= 0.0f) ? UINT32_MAX : 0u;
                    else if (op == 4u) ctx.vfp.u32[dst_idx] = (x < 0.0f) ? UINT32_MAX : 0u;
                    else if (op == 6u) ctx.vfp.s[dst_idx] = std::fabs(x);
                    else ctx.vfp.s[dst_idx] = -x;
                }
                return true;
            }
            if (!is_float && esize_sel == 2u) {
                for (std::uint32_t i = 0; i < d_count * 2u; ++i) {
                    const auto x = static_cast<std::int32_t>(ctx.vfp.u32[(vm * 2u + i) & 63u]);
                    const std::uint32_t dst_idx = (vd * 2u + i) & 63u;
                    if (op == 0u) ctx.vfp.u32[dst_idx] = (x > 0) ? UINT32_MAX : 0u;
                    else if (op == 1u) ctx.vfp.u32[dst_idx] = (x >= 0) ? UINT32_MAX : 0u;
                    else if (op == 2u) ctx.vfp.u32[dst_idx] = (x == 0) ? UINT32_MAX : 0u;
                    else if (op == 3u) ctx.vfp.u32[dst_idx] = (x <= 0) ? UINT32_MAX : 0u;
                    else if (op == 4u) ctx.vfp.u32[dst_idx] = (x < 0) ? UINT32_MAX : 0u;
                    else if (op == 6u) ctx.vfp.u32[dst_idx] = static_cast<std::uint32_t>(x < 0 ? -static_cast<std::int64_t>(x) : x);
                    else ctx.vfp.u32[dst_idx] = static_cast<std::uint32_t>(-static_cast<std::int64_t>(x));
                }
                return true;
            }
            if (!is_float && esize_sel == 1u) {
                for (std::uint32_t i = 0; i < d_count * 4u; ++i) {
                    const auto x = static_cast<std::int16_t>(load_lane16_elem(ctx, vm, i));
                    std::uint16_t r = 0u;
                    if (op == 0u) r = (x > 0) ? 0xFFFFu : 0u;
                    else if (op == 1u) r = (x >= 0) ? 0xFFFFu : 0u;
                    else if (op == 2u) r = (x == 0) ? 0xFFFFu : 0u;
                    else if (op == 3u) r = (x <= 0) ? 0xFFFFu : 0u;
                    else if (op == 4u) r = (x < 0) ? 0xFFFFu : 0u;
                    else if (op == 6u) r = static_cast<std::uint16_t>(x < 0 ? -x : x);
                    else r = static_cast<std::uint16_t>(-x);
                    store_lane16_elem(ctx, vd, i, r);
                }
                return true;
            }
            if (!is_float && esize_sel == 0u) {
                for (std::uint32_t i = 0; i < d_count * 8u; ++i) {
                    const auto x = static_cast<std::int8_t>(load_lane8_elem(ctx, vm, i));
                    std::uint8_t r = 0u;
                    if (op == 0u) r = (x > 0) ? 0xFFu : 0u;
                    else if (op == 1u) r = (x >= 0) ? 0xFFu : 0u;
                    else if (op == 2u) r = (x == 0) ? 0xFFu : 0u;
                    else if (op == 3u) r = (x <= 0) ? 0xFFu : 0u;
                    else if (op == 4u) r = (x < 0) ? 0xFFu : 0u;
                    else if (op == 6u) r = static_cast<std::uint8_t>(x < 0 ? -x : x);
                    else r = static_cast<std::uint8_t>(-x);
                    store_lane8_elem(ctx, vd, i, r);
                }
                return true;
            }
        }
    } else if (op1 == 2u) {
        if (u_bit && op2 == 0x00u) {
            // VSWP
            for (std::uint32_t d = 0; d < d_count; ++d) {
                std::swap(ctx.vfp.d[(vd + d) & 31u], ctx.vfp.d[(vm + d) & 31u]);
            }
            return true;
        }
        if (u_bit && op2 == 0x01u) {
            // VTRN
            if (esize_sel == 2u) {
                for (std::uint32_t d = 0; d < d_count; ++d) {
                    std::swap(ctx.vfp.u32[((vd + d) * 2u + 1u) & 63u], ctx.vfp.u32[((vm + d) * 2u) & 63u]);
                }
            } else if (esize_sel == 1u) {
                for (std::uint32_t i = 0; i < d_count * 4u; i += 2u) {
                    const std::uint16_t a = load_lane16_elem(ctx, vd, i + 1u);
                    const std::uint16_t b = load_lane16_elem(ctx, vm, i);
                    store_lane16_elem(ctx, vd, i + 1u, b);
                    store_lane16_elem(ctx, vm, i, a);
                }
            } else if (esize_sel == 0u) {
                for (std::uint32_t i = 0; i < d_count * 8u; i += 2u) {
                    const std::uint8_t a = load_lane8_elem(ctx, vd, i + 1u);
                    const std::uint8_t b = load_lane8_elem(ctx, vm, i);
                    store_lane8_elem(ctx, vd, i + 1u, b);
                    store_lane8_elem(ctx, vm, i, a);
                }
            }
            return true;
        }
        if (u_bit && (op2 == 0x02u || op2 == 0x03u)) {
            // VUZP (2) / VZIP (3)
            const std::uint32_t elems = (d_count * 64u) >> (esize_sel + 3u);
            std::uint32_t a[16]{};
            std::uint32_t b[16]{};
            for (std::uint32_t i = 0; i < elems; ++i) {
                if (esize_sel == 2u) {
                    a[i] = ctx.vfp.u32[(vd * 2u + i) & 63u];
                    b[i] = ctx.vfp.u32[(vm * 2u + i) & 63u];
                } else if (esize_sel == 1u) {
                    a[i] = load_lane16_elem(ctx, vd, i);
                    b[i] = load_lane16_elem(ctx, vm, i);
                } else {
                    a[i] = load_lane8_elem(ctx, vd, i);
                    b[i] = load_lane8_elem(ctx, vm, i);
                }
            }
            for (std::uint32_t i = 0; i < elems; ++i) {
                std::uint32_t oa = 0u, ob = 0u;
                if (op2 == 0x02u) {
                    const std::uint32_t half = elems / 2u;
                    oa = (i < half) ? a[i * 2u] : b[(i - half) * 2u];
                    ob = (i < half) ? a[i * 2u + 1u] : b[(i - half) * 2u + 1u];
                } else {
                    const std::uint32_t half = elems / 2u;
                    oa = ((i & 1u) == 0u) ? a[i / 2u] : b[i / 2u];
                    ob = ((i & 1u) == 0u) ? a[half + i / 2u] : b[half + i / 2u];
                }
                if (esize_sel == 2u) {
                    ctx.vfp.u32[(vd * 2u + i) & 63u] = oa;
                    ctx.vfp.u32[(vm * 2u + i) & 63u] = ob;
                } else if (esize_sel == 1u) {
                    store_lane16_elem(ctx, vd, i, static_cast<std::uint16_t>(oa));
                    store_lane16_elem(ctx, vm, i, static_cast<std::uint16_t>(ob));
                } else {
                    store_lane8_elem(ctx, vd, i, static_cast<std::uint8_t>(oa));
                    store_lane8_elem(ctx, vm, i, static_cast<std::uint8_t>(ob));
                }
            }
            return true;
        }
        if (op2 == 0x04u) {
            // VQMOVUN / VQMOVN (u_bit=1) or VMOVN (u_bit=0, bits[7:6]==0)
            const std::uint32_t cvt_op = (raw >> 6u) & 3u; // 01=S->U sat, 10=S->S sat, 11=U->U sat
            if (!u_bit && cvt_op == 0u) {
                if (esize_sel == 0u) {
                    for (std::uint32_t i = 0; i < 8u; ++i)
                        store_lane8_elem(ctx, vd, i, static_cast<std::uint8_t>(load_lane16_elem(ctx, vm, i)));
                } else if (esize_sel == 1u) {
                    for (std::uint32_t i = 0; i < 4u; ++i)
                        store_lane16_elem(ctx, vd, i, static_cast<std::uint16_t>(ctx.vfp.u32[(vm * 2u + i) & 63u]));
                } else if (esize_sel == 2u) {
                    for (std::uint32_t i = 0; i < 2u; ++i)
                        ctx.vfp.u32[(vd * 2u + i) & 63u] = static_cast<std::uint32_t>(ctx.vfp.d[(vm + i) & 31u]);
                }
                return true;
            }
            if (u_bit && cvt_op >= 1u) {
                if (esize_sel == 0u) {
                    for (std::uint32_t i = 0; i < 8u; ++i) {
                        const std::uint16_t raw16 = load_lane16_elem(ctx, vm, i);
                        const auto s16 = static_cast<std::int16_t>(raw16);
                        std::uint8_t r = 0u;
                        if (cvt_op == 1u) r = static_cast<std::uint8_t>(std::clamp<int>(s16, 0, 255));
                        else if (cvt_op == 2u) r = static_cast<std::uint8_t>(static_cast<std::int8_t>(std::clamp<int>(s16, -128, 127)));
                        else r = static_cast<std::uint8_t>(std::min<std::uint32_t>(raw16, 255u));
                        store_lane8_elem(ctx, vd, i, r);
                    }
                } else if (esize_sel == 1u) {
                    for (std::uint32_t i = 0; i < 4u; ++i) {
                        const std::uint32_t raw32 = ctx.vfp.u32[(vm * 2u + i) & 63u];
                        const auto s32 = static_cast<std::int32_t>(raw32);
                        std::uint16_t r = 0u;
                        if (cvt_op == 1u) r = static_cast<std::uint16_t>(std::clamp<std::int32_t>(s32, 0, 65535));
                        else if (cvt_op == 2u) r = static_cast<std::uint16_t>(static_cast<std::int16_t>(std::clamp<std::int32_t>(s32, -32768, 32767)));
                        else r = static_cast<std::uint16_t>(std::min<std::uint32_t>(raw32, 65535u));
                        store_lane16_elem(ctx, vd, i, r);
                    }
                }
                return true;
            }
        }
    } else if (op1 == 3u && esize_sel == 2u) {
        if (u_bit && (op2 == 0x0Au || op2 == 0x0Bu)) {
            // VRECPE.F32 (0xA) / VRSQRTE.F32 (0xB)
            for (std::uint32_t i = 0; i < d_count * 2u; ++i) {
                const float x = ctx.vfp.s[(vm * 2u + i) & 63u];
                ctx.vfp.s[(vd * 2u + i) & 63u] = (op2 == 0x0Au) ? (1.0f / x) : (1.0f / std::sqrt(x));
            }
            return true;
        }
        if (u_bit && (op2 >> 2u) == 3u) {
            // VCVT between F32 and S32/U32 (op2[1:0] = bits[8:7])
            const std::uint32_t cvt_op = op2 & 3u;
            for (std::uint32_t i = 0; i < d_count * 2u; ++i) {
                const std::uint32_t src_idx = (vm * 2u + i) & 63u;
                const std::uint32_t dst_idx = (vd * 2u + i) & 63u;
                if (cvt_op == 0u) ctx.vfp.s[dst_idx] = static_cast<float>(static_cast<std::int32_t>(ctx.vfp.u32[src_idx]));
                else if (cvt_op == 1u) ctx.vfp.s[dst_idx] = static_cast<float>(ctx.vfp.u32[src_idx]);
                else if (cvt_op == 2u) ctx.vfp.u32[dst_idx] = static_cast<std::uint32_t>(static_cast<std::int32_t>(ctx.vfp.s[src_idx]));
                else ctx.vfp.u32[dst_idx] = ctx.vfp.s[src_idx] <= 0.0f ? 0u : static_cast<std::uint32_t>(ctx.vfp.s[src_idx]);
            }
            return true;
        }
    }
    return false;
}
} // namespace

void exec_neon(ArmContext &ctx, GuestMemory::AotFastView &mem, std::uint32_t raw) {
    const bool u_bit = ((raw >> 28u) & 1u) != 0u;

    // 1. Core <-> NEON scalar/vector (0xEE000B10..0xEEFF0B90)
    if ((raw & 0x0F000F10u) == 0x0E000B10u) {
        const std::uint8_t rt = static_cast<std::uint8_t>((raw >> 12u) & 0xFu);
        const std::uint8_t vd = static_cast<std::uint8_t>((((raw >> 7u) & 1u) << 4u) | ((raw >> 16u) & 0xFu));
        const bool to_core = ((raw >> 20u) & 1u) != 0u;
        const bool bit23 = ((raw >> 23u) & 1u) != 0u;
        const std::uint32_t opc1 = (raw >> 21u) & 3u;
        const std::uint32_t opc2 = (raw >> 5u) & 3u;
        if (!to_core && bit23) {
            // VDUP.32/.16/.8 Dd/Qd, Rt
            const bool b = ((raw >> 22u) & 1u) != 0u;
            const bool e = ((raw >> 5u) & 1u) != 0u;
            const bool q = ((raw >> 21u) & 1u) != 0u;
            std::uint32_t val = ctx.gpr[rt];
            if (!b && e) val = (val & 0xFFFFu) * 0x00010001u;
            else if (b && !e) val = (val & 0xFFu) * 0x01010101u;
            const std::uint32_t d_count = q ? 2u : 1u;
            for (std::uint32_t i = 0; i < d_count * 2u; ++i) {
                ctx.vfp.u32[(vd * 2u + i) & 63u] = val;
            }
            return;
        }
        if (to_core) {
            if ((opc1 & 2u) == 0u && (opc2 & 1u) == 0u) {
                ctx.gpr[rt] = ctx.vfp.u32[(vd * 2u + (opc1 & 1u)) & 63u];
            } else if ((opc1 & 2u) == 0u && (opc2 & 1u) == 1u) {
                const std::uint16_t v = get_lane16(ctx, vd, ((opc1 & 1u) << 1u) | (opc2 >> 1u));
                ctx.gpr[rt] = bit23 ? static_cast<std::uint32_t>(v)
                                    : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(v)));
            } else {
                const std::uint8_t v = get_lane8(ctx, vd, ((opc1 & 1u) << 2u) | opc2);
                ctx.gpr[rt] = bit23 ? static_cast<std::uint32_t>(v)
                                    : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(v)));
            }
            return;
        } else {
            if ((opc1 & 2u) == 0u && (opc2 & 1u) == 0u) {
                ctx.vfp.u32[(vd * 2u + (opc1 & 1u)) & 63u] = ctx.gpr[rt];
            } else if ((opc1 & 2u) == 0u && (opc2 & 1u) == 1u) {
                set_lane16(ctx, vd, ((opc1 & 1u) << 1u) | (opc2 >> 1u), static_cast<std::uint16_t>(ctx.gpr[rt]));
            } else {
                set_lane8(ctx, vd, ((opc1 & 1u) << 2u) | opc2, static_cast<std::uint8_t>(ctx.gpr[rt]));
            }
            return;
        }
    }

    // 2. NEON structure loads and stores (0xF9000000..0xF9FFFFFF)
    if ((raw & 0xFF000000u) == 0xF9000000u) {
        const bool load = ((raw >> 21u) & 1u) != 0u;
        const bool is_single_elem = ((raw >> 23u) & 1u) != 0u;
        const std::uint8_t rn = static_cast<std::uint8_t>((raw >> 16u) & 0xFu);
        const std::uint8_t rm = static_cast<std::uint8_t>(raw & 0xFu);
        const std::uint8_t vd = static_cast<std::uint8_t>((((raw >> 22u) & 1u) << 4u) | ((raw >> 12u) & 0xFu));
        const std::uint32_t addr = ctx.gpr[rn];
        if (is_single_elem) {
            const std::uint32_t opc = (raw >> 8u) & 0xFu;
            std::uint32_t step = 0u;
            if (opc == 0xCu && load) {
                const std::uint32_t esz = (raw >> 6u) & 3u;
                const std::uint32_t d_cnt = ((raw >> 5u) & 1u) != 0u ? 2u : 1u;
                std::uint32_t val32 = 0u;
                if (esz == 2u) { val32 = mem.load32(addr); step = 4u; }
                else if (esz == 1u) { val32 = static_cast<std::uint32_t>(mem.load16(addr)) * 0x00010001u; step = 2u; }
                else { val32 = static_cast<std::uint32_t>(mem.load8(addr)) * 0x01010101u; step = 1u; }
                for (std::uint32_t i = 0; i < d_cnt * 2u; ++i) {
                    ctx.vfp.u32[(vd * 2u + i) & 63u] = val32;
                }
            } else if (opc == 8u) {
                const auto lane = static_cast<unsigned>((raw >> 7u) & 1u);
                auto &word = ctx.vfp.u32[(vd * 2u + lane) & 63u];
                if (load) word = mem.load32(addr);
                else mem.store32(addr, word);
                step = 4u;
            } else if (opc == 4u) {
                const auto lane = static_cast<unsigned>((raw >> 6u) & 3u);
                if (load) set_lane16(ctx, vd, lane, mem.load16(addr));
                else mem.store16(addr, get_lane16(ctx, vd, lane));
                step = 2u;
            } else if (opc == 0u) {
                const auto lane = static_cast<unsigned>((raw >> 5u) & 7u);
                if (load) set_lane8(ctx, vd, lane, mem.load8(addr));
                else mem.store8(addr, get_lane8(ctx, vd, lane));
                step = 1u;
            }
            if (step != 0u) {
                if (rm == 13u) ctx.gpr[rn] += step;
                else if (rm != 15u) ctx.gpr[rn] += ctx.gpr[rm];
                return;
            }
        } else {
            const std::uint32_t type = (raw >> 8u) & 0xFu;
            // VLD2.32 / VST2.32 with two consecutive D registers per stream.
            // The audio transform advances 32 bytes, then rewinds a full block.
            if (type == 3u && ((raw >> 6u) & 3u) == 2u && vd <= 28u) {
                for (unsigned lane = 0; lane < 4; ++lane) {
                    for (unsigned stream = 0; stream < 2; ++stream) {
                        auto &word = ctx.vfp.u32[vd * 2 + stream * 4 + lane];
                        const auto at = addr + 8 * lane + 4 * stream;
                        if (load) word = mem.load32(at);
                        else mem.store32(at, word);
                    }
                }
                if (rm == 13u) ctx.gpr[rn] += 32u;
                else if (rm != 15u) ctx.gpr[rn] += ctx.gpr[rm];
                return;
            }
            if (type == 0x7u || type == 0xAu || type == 0x6u || type == 0x2u) {
                std::uint32_t regs = 1u;
                if (type == 0xAu) regs = 2u;
                else if (type == 0x6u) regs = 3u;
                else if (type == 0x2u) regs = 4u;
                for (std::uint32_t r = 0; r < regs; ++r) {
                    const std::uint32_t d_idx = (vd + r) & 31u;
                    if (load) ctx.vfp.d[d_idx] = mem.load64(addr + r * 8u);
                    else mem.store64(addr + r * 8u, ctx.vfp.d[d_idx]);
                }
                if (rm == 13u) ctx.gpr[rn] += regs * 8u;
                else if (rm != 15u) ctx.gpr[rn] += ctx.gpr[rm];
                return;
            }
        }
        static std::unordered_set<std::uint32_t> unimpl_f9;
        if (neon_trace_enabled() && unimpl_f9.size() < 256u && unimpl_f9.insert(raw).second) {
            std::cerr << "[NEON F9 UNIMPL] raw=0x" << std::hex << raw << std::dec << '\n';
        }
        return;
    }

    // 3. NEON Data Processing (0xEFxx / 0xFFxx)
    const std::uint8_t vd = static_cast<std::uint8_t>((((raw >> 22u) & 1u) << 4u) | ((raw >> 12u) & 0xFu));
    const std::uint8_t vn = static_cast<std::uint8_t>((((raw >> 7u) & 1u) << 4u) | ((raw >> 16u) & 0xFu));
    const std::uint8_t vm = static_cast<std::uint8_t>((((raw >> 5u) & 1u) << 4u) | (raw & 0xFu));
    const bool q = ((raw >> 6u) & 1u) != 0u;
    const std::uint32_t d_count = q ? 2u : 1u;
    const bool b23 = ((raw >> 23u) & 1u) != 0u;
    const std::uint32_t opc_low = (raw >> 8u) & 0xFu;
    const bool bit4 = ((raw >> 4u) & 1u) != 0u;
    const std::uint32_t sz = (raw >> 20u) & 3u;

    if (b23) {
        if (bit4) {
            // Modified immediate: bits[21:19] == 000, bit23 == 1, bit4 == 1
            if (((raw >> 19u) & 0x17u) == 0x10u) {
                const std::uint32_t cmode = opc_low;
                const std::uint32_t op = (raw >> 5u) & 1u;
                if (cmode != 0xFu || op == 0u) {
                    const std::uint32_t imm8 = (u_bit ? 0x80u : 0u) | (((raw >> 16u) & 7u) << 4u) | (raw & 0xFu);
                    if (cmode == 0xEu && op == 1u) {
                        std::uint64_t val64 = 0ull;
                        for (int b = 0; b < 8; ++b) {
                            if ((imm8 & (1u << b)) != 0u) val64 |= (0xFFull << (b * 8));
                        }
                        for (std::uint32_t i = 0; i < d_count; ++i) {
                            ctx.vfp.d[(vd + i) & 31u] = val64;
                        }
                    } else {
                        const std::uint32_t val32 = neon_expand_imm32(cmode, op, imm8);
                        const bool is_logic_rmw = (cmode < 0xCu) && ((cmode & 1u) == 1u);
                        for (std::uint32_t i = 0; i < d_count * 2u; ++i) {
                            std::uint32_t &dst = ctx.vfp.u32[(vd * 2u + i) & 63u];
                            if (is_logic_rmw) {
                                dst = op ? (dst & ~val32) : (dst | val32);
                            } else {
                                dst = op ? ~val32 : val32;
                            }
                        }
                    }
                    return;
                }
            }
            if (!exec_neon_shift_imm(ctx, raw, u_bit, vd, vm, q, d_count, opc_low)) {
                static std::unordered_set<std::uint32_t> unimpl_shift;
                if (neon_trace_enabled() && unimpl_shift.size() < 128u && unimpl_shift.insert(raw).second) {
                    std::cerr << "[NEON UNIMPL shift] raw=0x" << std::hex << raw << std::dec << '\n';
                }
            }
            return;
        }

        // bit4 == 0, b23 == 1
        if (sz == 3u) {
            if (!exec_neon_misc2(ctx, raw, u_bit, vd, q, d_count)) {
                static std::unordered_set<std::uint32_t> unimpl_misc2;
                if (neon_trace_enabled() && unimpl_misc2.size() < 128u && unimpl_misc2.insert(raw).second) {
                    std::cerr << "[NEON UNIMPL misc2] raw=0x" << std::hex << raw << std::dec << '\n';
                }
            }
            return;
        }

        // Two registers and a scalar (bit 6 == 1; u_bit is Q!)
        if (q) {
            const std::uint32_t d_out = u_bit ? 2u : 1u;
            const std::uint8_t scalar_d = static_cast<std::uint8_t>(raw & 0xFu);
            const std::uint32_t lane = (raw >> 5u) & 1u;
            if (sz == 2u && (opc_low == 9u || opc_low == 1u || opc_low == 5u)) {
                const float s = ctx.vfp.s[(scalar_d * 2u + lane) & 63u];
                for (std::uint32_t i = 0; i < d_out * 2u; ++i) {
                    const float a = ctx.vfp.s[(vn * 2u + i) & 63u];
                    float &dst = ctx.vfp.s[(vd * 2u + i) & 63u];
                    if (opc_low == 9u) dst = a * s;
                    else if (opc_low == 1u) dst += a * s;
                    else dst -= a * s;
                }
                return;
            }
            if ((opc_low == 8u || opc_low == 0u || opc_low == 4u) && (sz == 1u || sz == 2u)) {
                if (sz == 2u) {
                    const std::uint32_t s = ctx.vfp.u32[(scalar_d * 2u + lane) & 63u];
                    for (std::uint32_t i = 0; i < d_out * 2u; ++i) {
                        const std::uint32_t a = ctx.vfp.u32[(vn * 2u + i) & 63u];
                        std::uint32_t &dst = ctx.vfp.u32[(vd * 2u + i) & 63u];
                        if (opc_low == 8u) dst = a * s;
                        else if (opc_low == 0u) dst += a * s;
                        else dst -= a * s;
                    }
                    return;
                }
            }
            return;
        }

        // Three registers of different length (bit 6 == 0, sz != 3)
        if (opc_low == 0u && sz <= 2u) {
            // VADDL.S / VADDL.U
            if (sz == 0u) {
                for (std::uint32_t i = 0; i < 8u; ++i) {
                    const std::uint8_t a8 = get_lane8(ctx, vn, i);
                    const std::uint8_t b8 = get_lane8(ctx, vm, i);
                    const std::uint16_t r = u_bit
                        ? static_cast<std::uint16_t>(a8 + b8)
                        : static_cast<std::uint16_t>(static_cast<std::int16_t>(static_cast<std::int8_t>(a8)) +
                                                     static_cast<std::int16_t>(static_cast<std::int8_t>(b8)));
                    store_lane16_elem(ctx, vd, i, r);
                }
            } else if (sz == 1u) {
                for (std::uint32_t i = 0; i < 4u; ++i) {
                    const std::uint16_t a16 = get_lane16(ctx, vn, i);
                    const std::uint16_t b16 = get_lane16(ctx, vm, i);
                    ctx.vfp.u32[(vd * 2u + i) & 63u] = u_bit
                        ? (static_cast<std::uint32_t>(a16) + b16)
                        : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(a16)) +
                                                     static_cast<std::int32_t>(static_cast<std::int16_t>(b16)));
                }
            } else {
                for (std::uint32_t i = 0; i < 2u; ++i) {
                    const std::uint32_t a32 = ctx.vfp.u32[(vn * 2u + i) & 63u];
                    const std::uint32_t b32 = ctx.vfp.u32[(vm * 2u + i) & 63u];
                    ctx.vfp.d[(vd + i) & 31u] = u_bit
                        ? (static_cast<std::uint64_t>(a32) + b32)
                        : static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(a32)) +
                                                     static_cast<std::int64_t>(static_cast<std::int32_t>(b32)));
                }
            }
            return;
        }
        return;
    }

    // b23 == 0: Three registers of the same length
    // Bitwise & VBSL / VBIT / VBIF (opc_low == 1, bit4 == 1)
    if (opc_low == 1u && bit4) {
        for (std::uint32_t i = 0; i < d_count; ++i) {
            const std::uint64_t a = ctx.vfp.d[(vn + i) & 31u];
            const std::uint64_t b = ctx.vfp.d[(vm + i) & 31u];
            const std::uint64_t d = ctx.vfp.d[(vd + i) & 31u];
            std::uint64_t res = 0ull;
            if (!u_bit) {
                if (sz == 0u) res = a & b;
                else if (sz == 1u) res = a & ~b;
                else if (sz == 2u) res = a | b;
                else res = a | ~b;
            } else {
                if (sz == 0u) res = a ^ b;
                else if (sz == 1u) res = (a & d) | (b & ~d); // VBSL
                else if (sz == 2u) res = (a & b) | (d & ~b); // VBIT
                else res = (d & b) | (a & ~b);               // VBIF
            }
            ctx.vfp.d[(vd + i) & 31u] = res;
        }
        return;
    }

    // VRHADD / VHADD (opc_low == 0 or 1, bit4 == 0, b21 == 0/1 -> wait ol==1 is VRHADD, ol==0 is VHADD)
    if ((opc_low == 0u || opc_low == 1u) && !bit4 && sz <= 2u) {
        const std::uint32_t rnd = opc_low;
        if (sz == 0u) {
            for (std::uint32_t i = 0; i < d_count * 8u; ++i) {
                const std::uint8_t a8 = load_lane8_elem(ctx, vn, i);
                const std::uint8_t b8 = load_lane8_elem(ctx, vm, i);
                const std::int32_t sum = u_bit
                    ? (static_cast<std::int32_t>(a8) + b8 + static_cast<std::int32_t>(rnd))
                    : (static_cast<std::int8_t>(a8) + static_cast<std::int8_t>(b8) + static_cast<std::int32_t>(rnd));
                store_lane8_elem(ctx, vd, i, static_cast<std::uint8_t>(sum >> 1));
            }
        } else if (sz == 1u) {
            for (std::uint32_t i = 0; i < d_count * 4u; ++i) {
                const std::uint16_t a16 = load_lane16_elem(ctx, vn, i);
                const std::uint16_t b16 = load_lane16_elem(ctx, vm, i);
                const std::int32_t sum = u_bit
                    ? (static_cast<std::int32_t>(a16) + b16 + static_cast<std::int32_t>(rnd))
                    : (static_cast<std::int16_t>(a16) + static_cast<std::int16_t>(b16) + static_cast<std::int32_t>(rnd));
                store_lane16_elem(ctx, vd, i, static_cast<std::uint16_t>(sum >> 1));
            }
        } else {
            for (std::uint32_t i = 0; i < d_count * 2u; ++i) {
                const std::uint32_t a32 = ctx.vfp.u32[(vn * 2u + i) & 63u];
                const std::uint32_t b32 = ctx.vfp.u32[(vm * 2u + i) & 63u];
                const std::int64_t sum = u_bit
                    ? (static_cast<std::int64_t>(a32) + b32 + static_cast<std::int64_t>(rnd))
                    : (static_cast<std::int64_t>(static_cast<std::int32_t>(a32)) +
                       static_cast<std::int64_t>(static_cast<std::int32_t>(b32)) + static_cast<std::int64_t>(rnd));
                ctx.vfp.u32[(vd * 2u + i) & 63u] = static_cast<std::uint32_t>(sum >> 1);
            }
        }
        return;
    }

    // Float 3-reg (opc_low == 0xD, 0xE, 0xF) with F32 (bit 20 == 0)
    const bool b21 = (sz & 2u) != 0u;
    if ((sz & 1u) == 0u) {
        if (opc_low == 0xDu) {
            if (!u_bit && !bit4) {
                // VADD.F32 / VSUB.F32
                for (std::uint32_t i = 0; i < d_count * 2u; ++i) {
                    const float a = ctx.vfp.s[(vn * 2u + i) & 63u];
                    const float b = ctx.vfp.s[(vm * 2u + i) & 63u];
                    ctx.vfp.s[(vd * 2u + i) & 63u] = b21 ? (a - b) : (a + b);
                }
                return;
            }
            if (!u_bit && bit4) {
                // VMLA.F32 / VMLS.F32
                for (std::uint32_t i = 0; i < d_count * 2u; ++i) {
                    const float p = ctx.vfp.s[(vn * 2u + i) & 63u] * ctx.vfp.s[(vm * 2u + i) & 63u];
                    float &dst = ctx.vfp.s[(vd * 2u + i) & 63u];
                    dst = b21 ? (dst - p) : (dst + p);
                }
                return;
            }
            if (u_bit && !bit4 && !b21) {
                // VPADD.F32 Dd, Dn, Dm
                const float r0 = ctx.vfp.s[(vn * 2u) & 63u] + ctx.vfp.s[(vn * 2u + 1u) & 63u];
                const float r1 = ctx.vfp.s[(vm * 2u) & 63u] + ctx.vfp.s[(vm * 2u + 1u) & 63u];
                ctx.vfp.s[(vd * 2u) & 63u] = r0;
                ctx.vfp.s[(vd * 2u + 1u) & 63u] = r1;
                return;
            }
            if (u_bit && bit4 && !b21) {
                // VMUL.F32
                for (std::uint32_t i = 0; i < d_count * 2u; ++i) {
                    ctx.vfp.s[(vd * 2u + i) & 63u] = ctx.vfp.s[(vn * 2u + i) & 63u] * ctx.vfp.s[(vm * 2u + i) & 63u];
                }
                return;
            }
        }
        if (opc_low == 0xFu && !u_bit) {
            for (std::uint32_t i = 0; i < d_count * 2u; ++i) {
                const float a = ctx.vfp.s[(vn * 2u + i) & 63u];
                const float b = ctx.vfp.s[(vm * 2u + i) & 63u];
                float &dst = ctx.vfp.s[(vd * 2u + i) & 63u];
                if (!bit4) dst = b21 ? std::fmin(a, b) : std::fmax(a, b);           // VMIN.F32 / VMAX.F32
                else dst = b21 ? ((3.0f - a * b) * 0.5f) : (2.0f - a * b);          // VRSQRTS.F32 / VRECPS.F32
            }
            return;
        }
        if (opc_low == 0xEu) {
            for (std::uint32_t i = 0; i < d_count * 2u; ++i) {
                const float a = ctx.vfp.s[(vn * 2u + i) & 63u];
                const float b = ctx.vfp.s[(vm * 2u + i) & 63u];
                bool cond = false;
                if (!bit4 && !u_bit && !b21) cond = (a == b);
                else if (!bit4 && u_bit && !b21) cond = (a >= b);
                else if (!bit4 && u_bit && b21) cond = (a > b);
                else if (bit4 && u_bit && !b21) cond = (std::fabs(a) >= std::fabs(b));
                else if (bit4 && u_bit && b21) cond = (std::fabs(a) > std::fabs(b));
                ctx.vfp.u32[(vd * 2u + i) & 63u] = cond ? UINT32_MAX : 0u;
            }
            return;
        }
    }

    // Integer VADD / VSUB (.I8/.I16/.I32/.I64)
    if (opc_low == 0x8u && !bit4) {
        if (sz == 0u) {
            for (std::uint32_t i = 0; i < d_count * 8u; ++i) {
                const std::uint8_t a = load_lane8_elem(ctx, vn, i);
                const std::uint8_t b = load_lane8_elem(ctx, vm, i);
                store_lane8_elem(ctx, vd, i, u_bit ? static_cast<std::uint8_t>(a - b) : static_cast<std::uint8_t>(a + b));
            }
        } else if (sz == 1u) {
            for (std::uint32_t i = 0; i < d_count * 4u; ++i) {
                const std::uint16_t a = load_lane16_elem(ctx, vn, i);
                const std::uint16_t b = load_lane16_elem(ctx, vm, i);
                store_lane16_elem(ctx, vd, i, u_bit ? static_cast<std::uint16_t>(a - b) : static_cast<std::uint16_t>(a + b));
            }
        } else if (sz == 2u) {
            for (std::uint32_t i = 0; i < d_count * 2u; ++i) {
                const std::uint32_t a = ctx.vfp.u32[(vn * 2u + i) & 63u];
                const std::uint32_t b = ctx.vfp.u32[(vm * 2u + i) & 63u];
                ctx.vfp.u32[(vd * 2u + i) & 63u] = u_bit ? (a - b) : (a + b);
            }
        } else {
            for (std::uint32_t i = 0; i < d_count; ++i) {
                const std::uint64_t a = ctx.vfp.d[(vn + i) & 31u];
                const std::uint64_t b = ctx.vfp.d[(vm + i) & 31u];
                ctx.vfp.d[(vd + i) & 31u] = u_bit ? (a - b) : (a + b);
            }
        }
        return;
    }

    static std::unordered_set<std::uint32_t> unimpl_neon;
    if (neon_trace_enabled() && unimpl_neon.size() < 256u && unimpl_neon.insert(raw).second) {
        std::cerr << "[NEON UNIMPL] raw=0x" << std::hex << raw << std::dec << '\n';
    }
    (void)mem;
}

} // namespace vitarecomp
