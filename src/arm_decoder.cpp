#include "vitarecomp/arm_decoder.hpp"
#include "vitarecomp/common.hpp"

namespace vitarecomp {

namespace {

std::uint32_t expand_arm_imm12(std::uint32_t imm12) noexcept {
    const std::uint32_t unrotated = imm12 & 0xFFu;
    const std::uint32_t rot = ((imm12 >> 8u) & 0xFu) * 2u;
    return ror32(unrotated, rot);
}

std::uint32_t expand_thumb_imm12(std::uint32_t i, std::uint32_t imm3, std::uint32_t imm8) noexcept {
    const std::uint32_t imm12 = (i << 11u) | (imm3 << 8u) | imm8;
    if ((imm12 & 0xC00u) == 0u) {
        const std::uint32_t byte = imm8;
        switch ((imm12 >> 8u) & 3u) {
        case 0u: return byte;
        case 1u: return (byte << 16u) | byte;
        case 2u: return (byte << 24u) | (byte << 8u);
        case 3u: return (byte << 24u) | (byte << 16u) | (byte << 8u) | byte;
        }
    }
    const std::uint32_t unrotated = 0x80u | (imm8 & 0x7Fu);
    const std::uint32_t rot = (imm12 >> 7u) & 0x1Fu;
    return ror32(unrotated, rot);
}

ArmOpcodeKind map_arm_dp_op(std::uint32_t op) noexcept {
    switch (op & 0xFu) {
    case 0x0u: return ArmOpcodeKind::And;
    case 0x1u: return ArmOpcodeKind::Eor;
    case 0x2u: return ArmOpcodeKind::Sub;
    case 0x3u: return ArmOpcodeKind::Rsb;
    case 0x4u: return ArmOpcodeKind::Add;
    case 0x5u: return ArmOpcodeKind::Adc;
    case 0x6u: return ArmOpcodeKind::Sbc;
    case 0x7u: return ArmOpcodeKind::Rsc;
    case 0x8u: return ArmOpcodeKind::Tst;
    case 0x9u: return ArmOpcodeKind::Teq;
    case 0xAu: return ArmOpcodeKind::Cmp;
    case 0xBu: return ArmOpcodeKind::Cmn;
    case 0xCu: return ArmOpcodeKind::Orr;
    case 0xDu: return ArmOpcodeKind::Mov;
    case 0xEu: return ArmOpcodeKind::Bic;
    case 0xFu: return ArmOpcodeKind::Mvn;
    default: return ArmOpcodeKind::Undef;
    }
}

void set_shift_from_bits(DecodedArmInsn &out, std::uint32_t stype, std::uint32_t samount) noexcept {
    if (stype == 3u && samount == 0u) {
        out.shift_type = ShiftType::Rrx;
        out.shift_amount = 1u;
    } else {
        out.shift_type = static_cast<ShiftType>(stype & 3u);
        out.shift_amount = static_cast<std::uint8_t>(samount & 31u);
    }
}

std::uint8_t decode_vfp_reg(std::uint32_t base4, std::uint32_t bit1, bool is_double) noexcept {
    return static_cast<std::uint8_t>(is_double ? ((bit1 << 4u) | base4) : ((base4 << 1u) | bit1));
}

bool try_decode_vfp32(std::uint32_t word, DecodedArmInsn &d) noexcept {
    const std::uint32_t cp = (word >> 8u) & 0xFu;
    if (cp != 10u && cp != 11u) return false;
    d.is_double = (cp == 11u);
    const std::uint32_t op1_top = (word >> 24u) & 0xFu;

    // VFP Load/Store (0xC / 0xD)
    if ((op1_top & 0xEu) == 0xCu) {
        const std::uint32_t p = (word >> 24u) & 1u;
        const std::uint32_t u = (word >> 23u) & 1u;
        const std::uint32_t d_bit = (word >> 22u) & 1u;
        const std::uint32_t w = (word >> 21u) & 1u;
        const std::uint32_t l = (word >> 20u) & 1u;
        d.rn = static_cast<std::uint8_t>((word >> 16u) & 0xFu);
        d.rd = decode_vfp_reg((word >> 12u) & 0xFu, d_bit, d.is_double);
        d.add_offset = (u != 0u);
        d.writeback = (w != 0u);
        d.pre_index = (p != 0u);

        if (p == 0u && u == 0u && d_bit == 1u && w == 0u && (word & 0x000000D0u) == 0x00000010u) {
            // VMOV between two ARM core registers and Dm / (Sm, Sm+1) (bits[27:20] = 1100 010L)
            d.kind = ArmOpcodeKind::VmovCore;
            d.vfp_to_arm = (l != 0u);
            d.rt2 = static_cast<std::uint8_t>((word >> 16u) & 0xFu); // Rt2
            d.rm = static_cast<std::uint8_t>((word >> 12u) & 0xFu);  // Rt
            d.rd = decode_vfp_reg(word & 0xFu, (word >> 5u) & 1u, d.is_double);
            d.vfp_scalar_lane = true; // marks 64-bit 2-reg transfer
            return true;
        }
        if (p == 1u && w == 0u) {
            // VLDR / VSTR
            d.kind = (l != 0u) ? ArmOpcodeKind::Vldr : ArmOpcodeKind::Vstr;
            d.imm = (word & 0xFFu) << 2u;
            d.uses_imm = true;
            return true;
        }
        if ((p == 0u && u == 1u) || (p == 1u && u == 0u && w == 1u)) {
            // VLDM / VSTM / VPUSH / VPOP
            d.kind = (l != 0u) ? ArmOpcodeKind::Vldm : ArmOpcodeKind::Vstm;
            d.imm = word & 0xFFu; // register count (in 32-bit words)
            return true;
        }
        return false;
    }

    // VFP Data processing & register transfers (0xE)
    if (op1_top == 0xEu) {
        if ((word & 0x00000010u) != 0u) {
            // Register transfer (VMRS, VMOV Rt <-> Sn, VMOV Dd[i] <-> Rt, VDUP)
            if ((word & 0x0FF00FF0u) == 0x0EF00A10u) {
                d.kind = ArmOpcodeKind::Vmrs;
                d.rd = static_cast<std::uint8_t>((word >> 12u) & 0xFu);
                return true;
            }
            if ((word & 0x0FE00E70u) == 0x0E000A10u) {
                d.kind = ArmOpcodeKind::VmovCore;
                d.vfp_to_arm = ((word >> 20u) & 1u) != 0u;
                d.rd = static_cast<std::uint8_t>((word >> 12u) & 0xFu);
                d.rn = decode_vfp_reg((word >> 16u) & 0xFu, (word >> 7u) & 1u, false);
                return true;
            }
            if ((word & 0x0F900F70u) == 0x0E000B10u || (word & 0x0F100F70u) == 0x0E100B10u) {
                // VMOV.32 Dd[i], Rt  or  VMOV.32 Rt, Dn[i]
                d.kind = ArmOpcodeKind::VmovCore;
                d.vfp_to_arm = ((word >> 20u) & 1u) != 0u;
                d.vfp_scalar_lane = true;
                d.vfp_lane = static_cast<std::uint8_t>((word >> 21u) & 1u);
                d.rd = static_cast<std::uint8_t>((word >> 12u) & 0xFu);
                d.rn = decode_vfp_reg((word >> 16u) & 0xFu, (word >> 7u) & 1u, true);
                return true;
            }
            if (cp == 11u) {
                // VDUP / other scalar lane transfers -> Neon helper
                d.kind = ArmOpcodeKind::Neon;
                return true;
            }
            return false;
        }

        const std::uint32_t opc1 = (word >> 20u) & 0xFu;
        const std::uint32_t opc2 = (word >> 16u) & 0xFu;
        const std::uint32_t opc3 = (word >> 6u) & 3u;
        d.rd = decode_vfp_reg((word >> 12u) & 0xFu, (word >> 22u) & 1u, d.is_double);
        d.rn = decode_vfp_reg(opc2, (word >> 7u) & 1u, d.is_double);
        d.rm = decode_vfp_reg(word & 0xFu, (word >> 5u) & 1u, d.is_double);

        const std::uint32_t opc1_masked = opc1 & 0xBu;
        if (opc1_masked == 0x0u) { d.kind = (opc3 & 1u) ? ArmOpcodeKind::Vmls : ArmOpcodeKind::Vmla; return true; }
        if (opc1_masked == 0x1u) { d.kind = (opc3 & 1u) ? ArmOpcodeKind::Vnmls : ArmOpcodeKind::Vnmla; return true; }
        if (opc1_masked == 0x2u) { d.kind = (opc3 & 1u) ? ArmOpcodeKind::Vnmul : ArmOpcodeKind::Vmul; return true; }
        if (opc1_masked == 0x3u) { d.kind = (opc3 & 1u) ? ArmOpcodeKind::Vsub : ArmOpcodeKind::Vadd; return true; }
        if (opc1_masked == 0x8u && (opc3 & 1u) == 0u) { d.kind = ArmOpcodeKind::Vdiv; return true; }
        if (opc1_masked == 0xBu) {
            if ((opc3 & 1u) == 0u) {
                d.kind = ArmOpcodeKind::Vmov; // VMOV.F32/F64 #imm
                d.uses_imm = true;
                d.imm = ((word >> 12u) & 0xF0u) | (word & 0xFu);
                return true;
            }
            if (opc2 == 0x0u) { d.kind = (opc3 == 3u) ? ArmOpcodeKind::Vabs : ArmOpcodeKind::Vmov; return true; }
            if (opc2 == 0x1u) { d.kind = (opc3 == 3u) ? ArmOpcodeKind::Vsqrt : ArmOpcodeKind::Vneg; return true; }
            if (opc2 == 0x4u || opc2 == 0x5u) {
                d.kind = ArmOpcodeKind::Vcmp;
                d.vfp_cmp_zero = (opc2 == 0x5u);
                d.vfp_cmp_quiet = (opc3 == 1u);
                return true;
            }
            if (opc2 >= 0x7u) {
                d.kind = ArmOpcodeKind::Vcvt;
                d.vfp_cvt_op = static_cast<std::uint8_t>(opc2);
                // VCVT mixes register widths even when the source or
                // destination floating-point type is double.
                const bool single_dest = (opc2 == 7u && d.is_double) ||
                                         opc2 == 12u || opc2 == 13u;
                const bool single_source = (opc2 == 7u && !d.is_double) || opc2 == 8u;
                if (single_dest) {
                    d.rd = static_cast<std::uint8_t>(((word >> 12u) & 0xFu) * 2u + ((word >> 22u) & 1u));
                } else if (opc2 == 7u) {
                    d.rd = static_cast<std::uint8_t>(((word >> 12u) & 0xFu) + ((word >> 18u) & 0x10u));
                }
                if (single_source) {
                    d.rm = static_cast<std::uint8_t>((word & 0xFu) * 2u + ((word >> 5u) & 1u));
                }

                d.vfp_to_arm = (opc3 == 3u); // round-to-zero vs FPSCR
                d.uses_imm = ((word >> 7u) & 1u) != 0u; // bit 7 encodes signed/unsigned or F64->F32
                return true;
            }
        }
    }
    return false;
}

} // namespace

bool is_thumb32_prefix(std::uint16_t hw1) noexcept {
    const std::uint16_t top5 = hw1 >> 11u;
    return top5 == 0x1Du || top5 == 0x1Eu || top5 == 0x1Fu;
}

const char *opcode_name(ArmOpcodeKind kind) noexcept {
    switch (kind) {
    case ArmOpcodeKind::Undef: return "undef";
    case ArmOpcodeKind::Nop: return "nop";
    case ArmOpcodeKind::Svc: return "svc";
    case ArmOpcodeKind::And: return "and";
    case ArmOpcodeKind::Eor: return "eor";
    case ArmOpcodeKind::Sub: return "sub";
    case ArmOpcodeKind::Rsb: return "rsb";
    case ArmOpcodeKind::Add: return "add";
    case ArmOpcodeKind::Adc: return "adc";
    case ArmOpcodeKind::Sbc: return "sbc";
    case ArmOpcodeKind::Rsc: return "rsc";
    case ArmOpcodeKind::Tst: return "tst";
    case ArmOpcodeKind::Teq: return "teq";
    case ArmOpcodeKind::Cmp: return "cmp";
    case ArmOpcodeKind::Cmn: return "cmn";
    case ArmOpcodeKind::Orr: return "orr";
    case ArmOpcodeKind::Orn: return "orn";
    case ArmOpcodeKind::Mov: return "mov";
    case ArmOpcodeKind::Bic: return "bic";
    case ArmOpcodeKind::Mvn: return "mvn";
    case ArmOpcodeKind::Movw: return "movw";
    case ArmOpcodeKind::Movt: return "movt";
    case ArmOpcodeKind::Mul: return "mul";
    case ArmOpcodeKind::Mla: return "mla";
    case ArmOpcodeKind::Mls: return "mls";
    case ArmOpcodeKind::Umull: return "umull";
    case ArmOpcodeKind::Smull: return "smull";
    case ArmOpcodeKind::Udiv: return "udiv";
    case ArmOpcodeKind::Sdiv: return "sdiv";
    case ArmOpcodeKind::Clz: return "clz";
    case ArmOpcodeKind::Rev: return "rev";
    case ArmOpcodeKind::Rev16: return "rev16";
    case ArmOpcodeKind::Ubfx: return "ubfx";
    case ArmOpcodeKind::Sbfx: return "sbfx";
    case ArmOpcodeKind::Bfi: return "bfi";
    case ArmOpcodeKind::Bfc: return "bfc";
    case ArmOpcodeKind::Uxtb: return "uxtb";
    case ArmOpcodeKind::Uxth: return "uxth";
    case ArmOpcodeKind::Sxtb: return "sxtb";
    case ArmOpcodeKind::Sxth: return "sxth";
    case ArmOpcodeKind::Ssat: return "ssat";
    case ArmOpcodeKind::Usat: return "usat";
    case ArmOpcodeKind::B: return "b";
    case ArmOpcodeKind::Bl: return "bl";
    case ArmOpcodeKind::Bx: return "bx";
    case ArmOpcodeKind::BlxReg: return "blx";
    case ArmOpcodeKind::BlxImm: return "blx";
    case ArmOpcodeKind::Cbz: return "cbz";
    case ArmOpcodeKind::Cbnz: return "cbnz";
    case ArmOpcodeKind::Tbb: return "tbb";
    case ArmOpcodeKind::Tbh: return "tbh";
    case ArmOpcodeKind::It: return "it";
    case ArmOpcodeKind::Ldr: return "ldr";
    case ArmOpcodeKind::Ldrb: return "ldrb";
    case ArmOpcodeKind::Ldrh: return "ldrh";
    case ArmOpcodeKind::Ldrsb: return "ldrsb";
    case ArmOpcodeKind::Ldrsh: return "ldrsh";
    case ArmOpcodeKind::Str: return "str";
    case ArmOpcodeKind::Strb: return "strb";
    case ArmOpcodeKind::Strh: return "strh";
    case ArmOpcodeKind::Ldrd: return "ldrd";
    case ArmOpcodeKind::Strd: return "strd";
    case ArmOpcodeKind::Ldm: return "ldm";
    case ArmOpcodeKind::Stm: return "stm";
    case ArmOpcodeKind::Ldrex: return "ldrex";
    case ArmOpcodeKind::Strex: return "strex";
    case ArmOpcodeKind::Dmb: return "dmb";
    case ArmOpcodeKind::Dsb: return "dsb";
    case ArmOpcodeKind::Isb: return "isb";
    case ArmOpcodeKind::Mrc: return "mrc";
    case ArmOpcodeKind::Mrs: return "mrs";
    case ArmOpcodeKind::Msr: return "msr";
    case ArmOpcodeKind::Vldr: return "vldr";
    case ArmOpcodeKind::Vstr: return "vstr";
    case ArmOpcodeKind::Vldm: return "vldm";
    case ArmOpcodeKind::Vstm: return "vstm";
    case ArmOpcodeKind::Vmov: return "vmov";
    case ArmOpcodeKind::VmovCore: return "vmov_core";
    case ArmOpcodeKind::Vadd: return "vadd";
    case ArmOpcodeKind::Vsub: return "vsub";
    case ArmOpcodeKind::Vmul: return "vmul";
    case ArmOpcodeKind::Vdiv: return "vdiv";
    case ArmOpcodeKind::Vmla: return "vmla";
    case ArmOpcodeKind::Vmls: return "vmls";
    case ArmOpcodeKind::Vnmla: return "vnmla";
    case ArmOpcodeKind::Vnmls: return "vnmls";
    case ArmOpcodeKind::Vnmul: return "vnmul";
    case ArmOpcodeKind::Vabs: return "vabs";
    case ArmOpcodeKind::Vneg: return "vneg";
    case ArmOpcodeKind::Vsqrt: return "vsqrt";
    case ArmOpcodeKind::Vcmp: return "vcmp";
    case ArmOpcodeKind::Vmrs: return "vmrs";
    case ArmOpcodeKind::Vcvt: return "vcvt";
    case ArmOpcodeKind::Neon: return "neon";
    }
    return "undef";
}

DecodedArmInsn decode_arm32(std::uint32_t address, std::uint32_t word) {
    DecodedArmInsn d;
    d.address = address;
    d.raw = word;
    d.byte_length = 4u;
    d.mode = IsaMode::Arm;
    d.cond = static_cast<ArmCondition>((word >> 28u) & 0xFu);

    // Unconditional space (cond == 0xF)
    if (d.cond == ArmCondition::Nv) {
        if ((word & 0xFE000000u) == 0xFA000000u) {
            // BLX (immediate) -> switches to Thumb
            const std::uint32_t h = (word >> 24u) & 1u;
            const std::int32_t imm24 = sign_extend(word & 0x00FFFFFFu, 24);
            d.kind = ArmOpcodeKind::BlxImm;
            d.target_address = static_cast<std::uint32_t>(static_cast<std::int32_t>(address + 8u) + (imm24 << 2) +
                                                          static_cast<std::int32_t>(h << 1));
            d.target_mode = IsaMode::Thumb;
            d.has_branch_target = true;
            d.is_call = true;
            return d;
        }
        if ((word & 0xFFFFFFF0u) == 0xF57FF050u) {
            d.kind = ArmOpcodeKind::Dmb;
            return d;
        }
        if ((word & 0xFFFFFFF0u) == 0xF57FF040u) {
            d.kind = ArmOpcodeKind::Dsb;
            return d;
        }
        if ((word & 0xFFFFFFF0u) == 0xF57FF060u) {
            d.kind = ArmOpcodeKind::Isb;
            return d;
        }
        return d;
    }

    const std::uint32_t op1 = (word >> 25u) & 0x7u;

    // NOP / hints
    if ((word & 0x0FFFFFFFu) == 0x0320F000u) {
        d.kind = ArmOpcodeKind::Nop;
        return d;
    }

    // SVC #imm24
    if ((word & 0x0F000000u) == 0x0F000000u) {
        d.kind = ArmOpcodeKind::Svc;
        d.imm = word & 0x00FFFFFFu;
        return d;
    }

    // Coprocessor / VFP space (op1 == 6 or 7)
    if (op1 == 6u || op1 == 7u) {
        const std::uint32_t cp = (word >> 8u) & 0xFu;
        if (cp == 15u && (word & 0x0F100010u) == 0x0E100010u) {
            // MRC p15, opc1, Rt, CRn, CRm, opc2
            d.kind = ArmOpcodeKind::Mrc;
            d.coproc = 15u;
            d.opc1 = static_cast<std::uint8_t>((word >> 21u) & 7u);
            d.crn = static_cast<std::uint8_t>((word >> 16u) & 0xFu);
            d.rd = static_cast<std::uint8_t>((word >> 12u) & 0xFu);
            d.opc2 = static_cast<std::uint8_t>((word >> 5u) & 7u);
            d.crm = static_cast<std::uint8_t>(word & 0xFu);
            return d;
        }
        if (try_decode_vfp32(word, d)) {
            return d;
        }
        return d;
    }

    // Branches B / BL (op1 == 5)
    if (op1 == 5u) {
        const bool link = ((word >> 24u) & 1u) != 0u;
        const std::int32_t imm24 = sign_extend(word & 0x00FFFFFFu, 24);
        d.kind = link ? ArmOpcodeKind::Bl : ArmOpcodeKind::B;
        d.target_address = static_cast<std::uint32_t>(static_cast<std::int32_t>(address + 8u) + (imm24 << 2));
        d.target_mode = IsaMode::Arm;
        d.has_branch_target = true;
        d.is_call = link;
        d.is_unconditional_branch = (!link && d.cond == ArmCondition::Al);
        return d;
    }

    // BX / BLX (register)
    if ((word & 0x0FFFFFF0u) == 0x012FFF10u) {
        d.kind = ArmOpcodeKind::Bx;
        d.rm = static_cast<std::uint8_t>(word & 0xFu);
        d.is_return = (d.rm == 14u);
        d.is_indirect_branch = (d.rm != 14u);
        d.is_unconditional_branch = (d.cond == ArmCondition::Al);
        return d;
    }
    if ((word & 0x0FFFFFF0u) == 0x012FFF30u) {
        d.kind = ArmOpcodeKind::BlxReg;
        d.rm = static_cast<std::uint8_t>(word & 0xFu);
        d.is_call = true;
        d.is_indirect_branch = true;
        return d;
    }

    // CLZ
    if ((word & 0x0FFF0FF0u) == 0x016F0F10u) {
        d.kind = ArmOpcodeKind::Clz;
        d.rd = static_cast<std::uint8_t>((word >> 12u) & 0xFu);
        d.rm = static_cast<std::uint8_t>(word & 0xFu);
        return d;
    }

    // MOVW / MOVT
    if ((word & 0x0FB00000u) == 0x03000000u) {
        d.kind = ((word >> 22u) & 1u) != 0u ? ArmOpcodeKind::Movt : ArmOpcodeKind::Movw;
        d.rd = static_cast<std::uint8_t>((word >> 12u) & 0xFu);
        d.imm = ((word >> 4u) & 0xF000u) | (word & 0x0FFFu);
        d.uses_imm = true;
        return d;
    }

    // Multiply (op1 == 0, bits[7:4] == 9)
    if (op1 == 0u && ((word >> 4u) & 0xFu) == 0x9u) {
        const std::uint32_t op = (word >> 21u) & 0xFu;
        d.set_flags = ((word >> 20u) & 1u) != 0u;
        d.rd = static_cast<std::uint8_t>((word >> 16u) & 0xFu);
        d.rt2 = static_cast<std::uint8_t>((word >> 12u) & 0xFu); // Ra / RdLo
        d.rs = static_cast<std::uint8_t>((word >> 8u) & 0xFu);
        d.rm = static_cast<std::uint8_t>(word & 0xFu);
        if (op == 0u) { d.kind = ArmOpcodeKind::Mul; return d; }
        if (op == 1u) { d.kind = ArmOpcodeKind::Mla; return d; }
        if (op == 3u) { d.kind = ArmOpcodeKind::Mls; d.set_flags = false; return d; }
        if (op == 4u) { d.kind = ArmOpcodeKind::Umull; return d; }
        if (op == 6u) { d.kind = ArmOpcodeKind::Smull; return d; }
    }

    // LDREX / STREX
    if ((word & 0x0FF00FFFu) == 0x01900F9Fu) {
        d.kind = ArmOpcodeKind::Ldrex;
        d.rn = static_cast<std::uint8_t>((word >> 16u) & 0xFu);
        d.rd = static_cast<std::uint8_t>((word >> 12u) & 0xFu);
        return d;
    }
    if ((word & 0x0FF00FF0u) == 0x01800F90u) {
        d.kind = ArmOpcodeKind::Strex;
        d.rn = static_cast<std::uint8_t>((word >> 16u) & 0xFu);
        d.rd = static_cast<std::uint8_t>((word >> 12u) & 0xFu);
        d.rm = static_cast<std::uint8_t>(word & 0xFu);
        return d;
    }

    // Extra load/store (halfword, signed byte, doubleword): op1 == 0, bit7==1, bit4==1
    if (op1 == 0u && ((word & 0x90u) == 0x90u) && (((word >> 4u) & 0xFu) != 9u)) {
        const std::uint32_t op2 = (word >> 5u) & 3u;
        const bool load = ((word >> 20u) & 1u) != 0u;
        d.pre_index = ((word >> 24u) & 1u) != 0u;
        d.add_offset = ((word >> 23u) & 1u) != 0u;
        d.uses_imm = ((word >> 22u) & 1u) != 0u;
        d.writeback = ((word >> 21u) & 1u) != 0u;
        d.rn = static_cast<std::uint8_t>((word >> 16u) & 0xFu);
        d.rd = static_cast<std::uint8_t>((word >> 12u) & 0xFu);
        if (d.uses_imm) {
            d.imm = ((word >> 4u) & 0xF0u) | (word & 0xFu);
        } else {
            d.rm = static_cast<std::uint8_t>(word & 0xFu);
            d.uses_reg_offset = true;
        }
        if (op2 == 1u) d.kind = load ? ArmOpcodeKind::Ldrh : ArmOpcodeKind::Strh;
        else if (op2 == 2u) d.kind = load ? ArmOpcodeKind::Ldrsb : ArmOpcodeKind::Ldrd;
        else if (op2 == 3u) d.kind = load ? ArmOpcodeKind::Ldrsh : ArmOpcodeKind::Strd;
        if (d.kind == ArmOpcodeKind::Ldrd || d.kind == ArmOpcodeKind::Strd) d.rt2 = d.rd + 1u;
        return d;
    }

    // MRS / MSR
    if ((word & 0x0FBF0FFFu) == 0x010F0000u) {
        d.kind = ArmOpcodeKind::Mrs;
        d.rd = static_cast<std::uint8_t>((word >> 12u) & 0xFu);
        return d;
    }

    // Data processing (op1 == 0 or op1 == 1)
    if (op1 == 0u || op1 == 1u) {
        const std::uint32_t opcode = (word >> 21u) & 0xFu;
        const bool s = ((word >> 20u) & 1u) != 0u;
        if ((opcode >= 8u && opcode <= 11u) && !s) {
            // Miscellaneous instructions (already handled BX/BLX/CLZ above)
            return d;
        }
        d.kind = map_arm_dp_op(opcode);
        d.set_flags = s;
        d.rn = static_cast<std::uint8_t>((word >> 16u) & 0xFu);
        d.rd = static_cast<std::uint8_t>((word >> 12u) & 0xFu);
        if (op1 == 1u) {
            d.uses_imm = true;
            d.imm = expand_arm_imm12(word & 0xFFFu);
        } else {
            d.rm = static_cast<std::uint8_t>(word & 0xFu);
            if ((word & 0x10u) != 0u) {
                d.uses_reg_shift = true;
                d.rs = static_cast<std::uint8_t>((word >> 8u) & 0xFu);
                d.shift_type = static_cast<ShiftType>((word >> 5u) & 3u);
            } else {
                set_shift_from_bits(d, (word >> 5u) & 3u, (word >> 7u) & 0x1Fu);
            }
        }
        if (d.rd == 15u && d.kind == ArmOpcodeKind::Mov && d.rm == 14u && !d.uses_imm) {
            d.is_return = true;
            d.is_unconditional_branch = (d.cond == ArmCondition::Al);
        } else if (d.rd == 15u && !(opcode >= 8u && opcode <= 11u)) {
            d.is_indirect_branch = true;
        }
        return d;
    }

    // Single load / store (op1 == 2 or op1 == 3)
    if (op1 == 2u || op1 == 3u) {
        // UXT / SXT / REV / BFX / BFI media space in op1 == 3, bit4 == 1
        if (op1 == 3u && ((word >> 4u) & 1u) != 0u) {
            if ((word & 0x0FFF0FF0u) == 0x06EF0070u) {
                d.kind = ArmOpcodeKind::Uxtb;
                d.rd = static_cast<std::uint8_t>((word >> 12u) & 0xFu);
                d.rm = static_cast<std::uint8_t>(word & 0xFu);
                return d;
            }
            if ((word & 0x0FFF0FF0u) == 0x06FF0070u) {
                d.kind = ArmOpcodeKind::Uxth;
                d.rd = static_cast<std::uint8_t>((word >> 12u) & 0xFu);
                d.rm = static_cast<std::uint8_t>(word & 0xFu);
                return d;
            }
            if ((word & 0x0FFF0FF0u) == 0x06AF0070u) {
                d.kind = ArmOpcodeKind::Sxtb;
                d.rd = static_cast<std::uint8_t>((word >> 12u) & 0xFu);
                d.rm = static_cast<std::uint8_t>(word & 0xFu);
                return d;
            }
            if ((word & 0x0FFF0FF0u) == 0x06BF0070u) {
                d.kind = ArmOpcodeKind::Sxth;
                d.rd = static_cast<std::uint8_t>((word >> 12u) & 0xFu);
                d.rm = static_cast<std::uint8_t>(word & 0xFu);
                return d;
            }
            if ((word & 0x0FFF0FF0u) == 0x06BF0F30u) {
                d.kind = ArmOpcodeKind::Rev;
                d.rd = static_cast<std::uint8_t>((word >> 12u) & 0xFu);
                d.rm = static_cast<std::uint8_t>(word & 0xFu);
                return d;
            }
            if ((word & 0x0FE00070u) == 0x07E00050u) {
                d.kind = ArmOpcodeKind::Ubfx;
                d.rd = static_cast<std::uint8_t>((word >> 12u) & 0xFu);
                d.rm = static_cast<std::uint8_t>(word & 0xFu);
                d.shift_amount = static_cast<std::uint8_t>((word >> 7u) & 0x1Fu);
                d.imm = ((word >> 16u) & 0x1Fu) + 1u;
                return d;
            }
            if ((word & 0x0FE00070u) == 0x07A00050u) {
                d.kind = ArmOpcodeKind::Sbfx;
                d.rd = static_cast<std::uint8_t>((word >> 12u) & 0xFu);
                d.rm = static_cast<std::uint8_t>(word & 0xFu);
                d.shift_amount = static_cast<std::uint8_t>((word >> 7u) & 0x1Fu);
                d.imm = ((word >> 16u) & 0x1Fu) + 1u;
                return d;
            }
            if ((word & 0x0FE00030u) == 0x06A00010u || (word & 0x0FE00030u) == 0x06E00010u) {
                const bool is_unsigned = ((word >> 22u) & 1u) != 0u;
                const bool asr_shift = ((word >> 6u) & 1u) != 0u;
                const std::uint32_t shift_imm = (word >> 7u) & 0x1Fu;
                d.kind = is_unsigned ? ArmOpcodeKind::Usat : ArmOpcodeKind::Ssat;
                d.rd = static_cast<std::uint8_t>((word >> 12u) & 0xFu);
                d.rm = static_cast<std::uint8_t>(word & 0xFu);
                d.shift_type = asr_shift ? ShiftType::Asr : ShiftType::Lsl;
                d.shift_amount = (asr_shift && shift_imm == 0u) ? 32u : static_cast<std::uint8_t>(shift_imm);
                const std::uint32_t sat_imm = (word >> 16u) & 0x1Fu;
                d.imm = is_unsigned ? sat_imm : (sat_imm + 1u);
                return d;
            }
            return d;
        }

        const bool load = ((word >> 20u) & 1u) != 0u;
        const bool byte = ((word >> 22u) & 1u) != 0u;
        d.kind = load ? (byte ? ArmOpcodeKind::Ldrb : ArmOpcodeKind::Ldr)
                      : (byte ? ArmOpcodeKind::Strb : ArmOpcodeKind::Str);
        d.pre_index = ((word >> 24u) & 1u) != 0u;
        d.add_offset = ((word >> 23u) & 1u) != 0u;
        d.writeback = ((word >> 21u) & 1u) != 0u;
        d.rn = static_cast<std::uint8_t>((word >> 16u) & 0xFu);
        d.rd = static_cast<std::uint8_t>((word >> 12u) & 0xFu);
        if (op1 == 2u) {
            d.uses_imm = true;
            d.imm = word & 0xFFFu;
        } else {
            d.uses_reg_offset = true;
            d.rm = static_cast<std::uint8_t>(word & 0xFu);
            set_shift_from_bits(d, (word >> 5u) & 3u, (word >> 7u) & 0x1Fu);
        }
        if (load && d.rd == 15u) d.is_indirect_branch = true;
        return d;
    }

    // LDM / STM (op1 == 4)
    if (op1 == 4u) {
        const bool load = ((word >> 20u) & 1u) != 0u;
        d.kind = load ? ArmOpcodeKind::Ldm : ArmOpcodeKind::Stm;
        d.pre_index = ((word >> 24u) & 1u) != 0u;  // P bit
        d.add_offset = ((word >> 23u) & 1u) != 0u; // U bit
        d.writeback = ((word >> 21u) & 1u) != 0u;  // W bit
        d.rn = static_cast<std::uint8_t>((word >> 16u) & 0xFu);
        d.reg_list = static_cast<std::uint16_t>(word & 0xFFFFu);
        if (load && (d.reg_list & (1u << 15u)) != 0u) {
            d.is_return = true;
            d.is_unconditional_branch = (d.cond == ArmCondition::Al);
        }
        return d;
    }

    return d;
}

DecodedArmInsn decode_thumb(std::uint32_t address, std::uint16_t hw1, std::uint16_t hw2) {
    DecodedArmInsn d;
    d.address = address;
    d.mode = IsaMode::Thumb;
    d.cond = ArmCondition::Al;

    if (is_thumb32_prefix(hw1)) {
        d.byte_length = 4u;
        d.is_thumb32 = true;
        d.raw = (static_cast<std::uint32_t>(hw1) << 16u) | hw2;
        const std::uint32_t op1 = (hw1 >> 11u) & 3u;
        const std::uint32_t op2 = (hw1 >> 4u) & 0x7Fu;
        const std::uint32_t op = (hw2 >> 15u) & 1u;

        // Thumb-2 VFPv3 / Coprocessor / NEON (check before op1==1 LDRD/STRD so 0xEC40/0xEC50 VMOV isn't shadowed)
        if ((hw1 & 0xEF00u) == 0xEF00u) {
            d.kind = ArmOpcodeKind::Neon;
            return d;
        }
        // Advanced SIMD element/structure load/store (VLD1..4 / VST1..4):
        // hw1 = 1111 1001 x D L 0 Rn  (bit4 == 0; LDRSB/LDRSH/PLI all have bit4 == 1).
        if ((hw1 & 0xFF10u) == 0xF900u) {
            d.kind = ArmOpcodeKind::Neon;
            return d;
        }
        if ((hw1 & 0xEC00u) == 0xEC00u) {
            if (try_decode_vfp32(d.raw, d)) {
                return d;
            }
        }

        // Thumb-2 Branches & Misc Control (op1 == 2, op == 1)
        if (op1 == 2u && op == 1u) {
            const std::uint32_t s = (hw1 >> 10u) & 1u;
            const std::uint32_t j1 = (hw2 >> 13u) & 1u;
            const std::uint32_t j2 = (hw2 >> 11u) & 1u;
            const std::uint32_t bit12 = (hw2 >> 12u) & 1u;
            const std::uint32_t bit14 = (hw2 >> 14u) & 1u;
            if (bit14 == 1u) {
                // BL or BLX (immediate)
                const std::uint32_t i1 = (~(j1 ^ s)) & 1u;
                const std::uint32_t i2 = (~(j2 ^ s)) & 1u;
                const std::uint32_t imm25 = (s << 24u) | (i1 << 23u) | (i2 << 22u) |
                                            ((hw1 & 0x3FFu) << 12u) | ((hw2 & 0x7FFu) << 1u);
                const std::int32_t off = sign_extend(imm25, 25);
                if (bit12 == 1u) {
                    d.kind = ArmOpcodeKind::Bl;
                    d.target_address = static_cast<std::uint32_t>(static_cast<std::int32_t>(address + 4u) + off);
                    d.target_mode = IsaMode::Thumb;
                } else {
                    d.kind = ArmOpcodeKind::BlxImm;
                    const std::uint32_t align_pc = (address + 4u) & ~3u;
                    d.target_address = static_cast<std::uint32_t>(static_cast<std::int32_t>(align_pc) + (off & ~3));
                    d.target_mode = IsaMode::Arm;
                }
                d.has_branch_target = true;
                d.is_call = true;
                return d;
            }
            if ((bit12 == 1u) && ((hw1 & 0x3F0u) != 0x380u)) {
                // Unconditional B.W
                const std::uint32_t i1 = (~(j1 ^ s)) & 1u;
                const std::uint32_t i2 = (~(j2 ^ s)) & 1u;
                const std::uint32_t imm25 = (s << 24u) | (i1 << 23u) | (i2 << 22u) |
                                            ((hw1 & 0x3FFu) << 12u) | ((hw2 & 0x7FFu) << 1u);
                d.kind = ArmOpcodeKind::B;
                d.target_address = static_cast<std::uint32_t>(static_cast<std::int32_t>(address + 4u) + sign_extend(imm25, 25));
                d.target_mode = IsaMode::Thumb;
                d.has_branch_target = true;
                d.is_unconditional_branch = true;
                return d;
            }
            if (bit12 == 0u && ((hw1 & 0x380u) != 0x380u)) {
                // Conditional B<cond>.W
                const std::uint32_t cond = (hw1 >> 6u) & 0xFu;
                const std::uint32_t imm21 = (s << 20u) | (j2 << 19u) | (j1 << 18u) |
                                            ((hw1 & 0x3Fu) << 12u) | ((hw2 & 0x7FFu) << 1u);
                d.kind = ArmOpcodeKind::B;
                d.cond = static_cast<ArmCondition>(cond);
                d.target_address = static_cast<std::uint32_t>(static_cast<std::int32_t>(address + 4u) + sign_extend(imm21, 21));
                d.target_mode = IsaMode::Thumb;
                d.has_branch_target = true;
                return d;
            }
            // NOP.W / barriers
            if (hw1 == 0xF3AFu && hw2 == 0x8000u) {
                d.kind = ArmOpcodeKind::Nop;
                return d;
            }
            if (hw1 == 0xF3BFu && (hw2 & 0xFFF0u) == 0x8F50u) { d.kind = ArmOpcodeKind::Dmb; return d; }
            if (hw1 == 0xF3BFu && (hw2 & 0xFFF0u) == 0x8F40u) { d.kind = ArmOpcodeKind::Dsb; return d; }
            if (hw1 == 0xF3BFu && (hw2 & 0xFFF0u) == 0x8F60u) { d.kind = ArmOpcodeKind::Isb; return d; }
        }

        // Thumb-2 Plain Binary Immediate: MOVW / MOVT / ADDW / SUBW / UBFX / SBFX / BFI / BFC
        if (op1 == 2u && op == 0u && ((hw1 & 0x0200u) != 0u)) {
            const std::uint32_t op_sub = (hw1 >> 4u) & 0x3Fu;
            d.rd = static_cast<std::uint8_t>((hw2 >> 8u) & 0xFu);
            d.rn = static_cast<std::uint8_t>(hw1 & 0xFu);
            if (op_sub == 0x24u || op_sub == 0x2Cu) {
                d.kind = (op_sub == 0x2Cu) ? ArmOpcodeKind::Movt : ArmOpcodeKind::Movw;
                d.imm = ((hw1 & 0xFu) << 12u) | (((hw1 >> 10u) & 1u) << 11u) |
                        (((hw2 >> 12u) & 7u) << 8u) | (hw2 & 0xFFu);
                d.uses_imm = true;
                return d;
            }
            if (op_sub == 0x20u || op_sub == 0x2Au) {
                d.kind = (op_sub == 0x20u) ? ArmOpcodeKind::Add : ArmOpcodeKind::Sub;
                d.imm = (((hw1 >> 10u) & 1u) << 11u) | (((hw2 >> 12u) & 7u) << 8u) | (hw2 & 0xFFu);
                d.uses_imm = true;
                return d;
            }
            if (op_sub == 0x34u || op_sub == 0x3Cu) {
                d.kind = (op_sub == 0x3Cu) ? ArmOpcodeKind::Ubfx : ArmOpcodeKind::Sbfx;
                d.rm = d.rn;
                d.shift_amount = static_cast<std::uint8_t>((((hw2 >> 12u) & 7u) << 2u) | ((hw2 >> 6u) & 3u));
                d.imm = (hw2 & 0x1Fu) + 1u;
                return d;
            }
            if (op_sub == 0x36u) {
                d.kind = (d.rn == 15u) ? ArmOpcodeKind::Bfc : ArmOpcodeKind::Bfi;
                d.rm = d.rn;
                d.shift_amount = static_cast<std::uint8_t>((((hw2 >> 12u) & 7u) << 2u) | ((hw2 >> 6u) & 3u));
                d.imm = (hw2 & 0x1Fu);
                return d;
            }
            if ((hw1 & 0x0400u) == 0u && (hw2 & 0x0020u) == 0u &&
                (op_sub == 0x30u || op_sub == 0x32u || op_sub == 0x38u || op_sub == 0x3Au)) {
                const bool is_unsigned = (op_sub & 0x08u) != 0u;
                const bool asr_shift = (op_sub & 0x02u) != 0u;
                const std::uint32_t shift_imm = (((hw2 >> 12u) & 7u) << 2u) | ((hw2 >> 6u) & 3u);
                if (!asr_shift || shift_imm != 0u) {
                    d.kind = is_unsigned ? ArmOpcodeKind::Usat : ArmOpcodeKind::Ssat;
                    d.rm = d.rn;
                    d.shift_type = asr_shift ? ShiftType::Asr : ShiftType::Lsl;
                    d.shift_amount = static_cast<std::uint8_t>(shift_imm);
                    d.imm = is_unsigned ? (hw2 & 0x1Fu) : ((hw2 & 0x1Fu) + 1u);
                    return d;
                }
            }
        }

        // Thumb-2 Data Processing Modified Immediate (op1 == 2, op == 0, bit9 == 0)
        if (op1 == 2u && op == 0u && ((hw1 & 0x0200u) == 0u)) {
            const std::uint32_t dp_op = (hw1 >> 5u) & 0xFu;
            d.set_flags = ((hw1 >> 4u) & 1u) != 0u;
            d.rn = static_cast<std::uint8_t>(hw1 & 0xFu);
            d.rd = static_cast<std::uint8_t>((hw2 >> 8u) & 0xFu);
            d.uses_imm = true;
            d.imm = expand_thumb_imm12((hw1 >> 10u) & 1u, (hw2 >> 12u) & 7u, hw2 & 0xFFu);
            switch (dp_op) {
            case 0x0u: d.kind = (d.rd == 15u && d.set_flags) ? ArmOpcodeKind::Tst : ArmOpcodeKind::And; break;
            case 0x1u: d.kind = ArmOpcodeKind::Bic; break;
            case 0x2u: d.kind = (d.rn == 15u) ? ArmOpcodeKind::Mov : ArmOpcodeKind::Orr; break;
            case 0x3u: d.kind = (d.rn == 15u) ? ArmOpcodeKind::Mvn : ArmOpcodeKind::Orn; break;
            case 0x4u: d.kind = (d.rd == 15u && d.set_flags) ? ArmOpcodeKind::Teq : ArmOpcodeKind::Eor; break;
            case 0x8u: d.kind = (d.rd == 15u && d.set_flags) ? ArmOpcodeKind::Cmn : ArmOpcodeKind::Add; break;
            case 0xAu: d.kind = ArmOpcodeKind::Adc; break;
            case 0xBu: d.kind = ArmOpcodeKind::Sbc; break;
            case 0xDu: d.kind = (d.rd == 15u && d.set_flags) ? ArmOpcodeKind::Cmp : ArmOpcodeKind::Sub; break;
            case 0xEu: d.kind = ArmOpcodeKind::Rsb; break;
            default: break;
            }
            return d;
        }

        // Thumb-2 Data Processing (shifted register): op1 == 1, (op2 & 0x60) == 0x20
        if (op1 == 1u && (op2 & 0x60u) == 0x20u) {
            const std::uint32_t dp_op = (hw1 >> 5u) & 0xFu;
            d.set_flags = ((hw1 >> 4u) & 1u) != 0u;
            d.rn = static_cast<std::uint8_t>(hw1 & 0xFu);
            d.rd = static_cast<std::uint8_t>((hw2 >> 8u) & 0xFu);
            d.rm = static_cast<std::uint8_t>(hw2 & 0xFu);
            const std::uint32_t samount = (((hw2 >> 12u) & 7u) << 2u) | ((hw2 >> 6u) & 3u);
            set_shift_from_bits(d, (hw2 >> 4u) & 3u, samount);
            switch (dp_op) {
            case 0x0u: d.kind = (d.rd == 15u && d.set_flags) ? ArmOpcodeKind::Tst : ArmOpcodeKind::And; break;
            case 0x1u: d.kind = ArmOpcodeKind::Bic; break;
            case 0x2u: d.kind = (d.rn == 15u) ? ArmOpcodeKind::Mov : ArmOpcodeKind::Orr; break;
            case 0x3u: d.kind = (d.rn == 15u) ? ArmOpcodeKind::Mvn : ArmOpcodeKind::Orn; break;
            case 0x4u: d.kind = (d.rd == 15u && d.set_flags) ? ArmOpcodeKind::Teq : ArmOpcodeKind::Eor; break;
            case 0x8u: d.kind = (d.rd == 15u && d.set_flags) ? ArmOpcodeKind::Cmn : ArmOpcodeKind::Add; break;
            case 0xAu: d.kind = ArmOpcodeKind::Adc; break;
            case 0xBu: d.kind = ArmOpcodeKind::Sbc; break;
            case 0xDu: d.kind = (d.rd == 15u && d.set_flags) ? ArmOpcodeKind::Cmp : ArmOpcodeKind::Sub; break;
            case 0xEu: d.kind = ArmOpcodeKind::Rsb; break;
            default: break;
            }
            return d;
        }

        // Thumb-2 Load/Store Multiple (op1 == 1, (op2 & 0x64) == 0x00)
        if (op1 == 1u && (op2 & 0x64u) == 0x00u) {
            const bool load = ((hw1 >> 4u) & 1u) != 0u;
            const std::uint32_t amode = (hw1 >> 7u) & 3u;
            d.kind = load ? ArmOpcodeKind::Ldm : ArmOpcodeKind::Stm;
            d.rn = static_cast<std::uint8_t>(hw1 & 0xFu);
            d.writeback = ((hw1 >> 5u) & 1u) != 0u;
            d.add_offset = (amode == 1u);
            d.pre_index = (amode == 2u);
            d.reg_list = hw2;
            if (load && (d.reg_list & (1u << 15u)) != 0u) {
                d.is_return = true;
                d.is_unconditional_branch = true;
            }
            return d;
        }

        // Thumb-2 TBB / TBH
        if (op1 == 1u && (hw1 & 0xFFF0u) == 0xE8D0u && (hw2 & 0xFFE0u) == 0xF000u) {
            const bool half = ((hw2 >> 4u) & 1u) != 0u;
            d.kind = half ? ArmOpcodeKind::Tbh : ArmOpcodeKind::Tbb;
            d.rn = static_cast<std::uint8_t>(hw1 & 0xFu);
            d.rm = static_cast<std::uint8_t>(hw2 & 0xFu);
            d.is_indirect_branch = true;
            d.is_unconditional_branch = true;
            return d;
        }

        // Thumb-2 LDRD / STRD / LDREX / STREX (op1 == 1, (op2 & 0x64) == 0x04)
        if (op1 == 1u && (op2 & 0x64u) == 0x04u) {
            const bool p = ((hw1 >> 8u) & 1u) != 0u;
            const bool u = ((hw1 >> 7u) & 1u) != 0u;
            const bool w = ((hw1 >> 5u) & 1u) != 0u;
            const bool l = ((hw1 >> 4u) & 1u) != 0u;
            d.rn = static_cast<std::uint8_t>(hw1 & 0xFu);
            d.rd = static_cast<std::uint8_t>((hw2 >> 12u) & 0xFu);
            d.rt2 = static_cast<std::uint8_t>((hw2 >> 8u) & 0xFu);
            d.uses_imm = true;
            d.imm = (hw2 & 0xFFu) << 2u;
            d.pre_index = p;
            d.add_offset = u;
            d.writeback = w;
            if (p || w) {
                d.kind = l ? ArmOpcodeKind::Ldrd : ArmOpcodeKind::Strd;
            } else if (!u) {
                d.kind = l ? ArmOpcodeKind::Ldrex : ArmOpcodeKind::Strex;
                if (!l) {
                    d.rm = d.rd; // Rt carries the value to store.
                    d.rd = d.rt2; // Rd receives the exclusive status.
                }
            }
            return d;
        }

        // Thumb-2 Data Processing (register): UXTB/UXTH/SXTB/SXTH/REV/CLZ/shifts (op1 == 3, (op2 & 0x70) == 0x20)
        if (op1 == 3u && (op2 & 0x70u) == 0x20u) {
            const std::uint32_t dp_op = (hw1 >> 4u) & 0xFu;
            d.rn = static_cast<std::uint8_t>(hw1 & 0xFu);
            d.rd = static_cast<std::uint8_t>((hw2 >> 8u) & 0xFu);
            d.rm = static_cast<std::uint8_t>(hw2 & 0xFu);
            if (dp_op <= 6u && (hw2 & 0x00F0u) == 0x0000u) {
                // LSL/LSR/ASR/ROR reg
                d.kind = ArmOpcodeKind::Mov;
                d.set_flags = (dp_op & 1u) != 0u;
                d.uses_reg_shift = true;
                d.rs = d.rm;
                d.rm = d.rn;
                d.shift_type = static_cast<ShiftType>((dp_op >> 1u) & 3u);
                return d;
            }
            if ((hw2 & 0x00C0u) == 0x0080u) {
                if (dp_op == 0u) { d.kind = ArmOpcodeKind::Sxth; return d; }
                if (dp_op == 1u) { d.kind = ArmOpcodeKind::Uxth; return d; }
                if (dp_op == 4u) { d.kind = ArmOpcodeKind::Sxtb; return d; }
                if (dp_op == 5u) { d.kind = ArmOpcodeKind::Uxtb; return d; }
                if (dp_op == 9u && ((hw2 >> 4u) & 3u) == 0u) { d.kind = ArmOpcodeKind::Rev; return d; }
                if (dp_op == 9u && ((hw2 >> 4u) & 3u) == 1u) { d.kind = ArmOpcodeKind::Rev16; return d; }
                if (dp_op == 11u && ((hw2 >> 4u) & 3u) == 0u) { d.kind = ArmOpcodeKind::Clz; return d; }
            }
        }

        // Thumb-2 Multiply & Divide (op1 == 3, (op2 & 0x70) == 0x30)
        if (op1 == 3u && (op2 & 0x70u) == 0x30u) {
            const std::uint32_t m_op1 = (hw1 >> 4u) & 7u;
            const std::uint32_t m_op2 = (hw2 >> 4u) & 0xFu;
            d.rn = static_cast<std::uint8_t>(hw1 & 0xFu);
            d.rd = static_cast<std::uint8_t>((hw2 >> 8u) & 0xFu);
            d.rm = static_cast<std::uint8_t>(hw2 & 0xFu);
            d.rt2 = static_cast<std::uint8_t>((hw2 >> 12u) & 0xFu);
            if ((hw1 & 0x0080u) == 0u) {
                if (m_op1 == 0u && m_op2 == 0u) {
                    d.kind = (d.rt2 == 15u) ? ArmOpcodeKind::Mul : ArmOpcodeKind::Mla;
                    return d;
                }
                if (m_op1 == 0u && m_op2 == 1u) {
                    d.kind = ArmOpcodeKind::Mls;
                    return d;
                }
            } else {
                if (m_op1 == 0u && m_op2 == 0u) { d.kind = ArmOpcodeKind::Smull; return d; }
                if (m_op1 == 2u && m_op2 == 0u) { d.kind = ArmOpcodeKind::Umull; return d; }
                if (m_op1 == 1u && m_op2 == 0xFu) { d.kind = ArmOpcodeKind::Sdiv; return d; }
                if (m_op1 == 3u && m_op2 == 0xFu) { d.kind = ArmOpcodeKind::Udiv; return d; }
            }
        }

        // Thumb-2 Load/Store Single Data Item (op1 == 3, (op2 & 0x60) == 0x00)
        if (op1 == 3u && (op2 & 0x60u) == 0x00u) {
            const bool load = ((hw1 >> 4u) & 1u) != 0u;
            const std::uint32_t size = (hw1 >> 5u) & 3u;
            const bool sign_ext = ((hw1 >> 8u) & 1u) != 0u;
            const bool u_imm12 = ((hw1 >> 7u) & 1u) != 0u;
            d.rn = static_cast<std::uint8_t>(hw1 & 0xFu);
            d.rd = static_cast<std::uint8_t>((hw2 >> 12u) & 0xFu);
            // PLD/PLI cache hints are encoded as byte loads into PC.
            if (load && size == 0u && d.rd == 15u) {
                d.kind = ArmOpcodeKind::Nop;
                return d;
            }
            if (size == 0u) d.kind = load ? (sign_ext ? ArmOpcodeKind::Ldrsb : ArmOpcodeKind::Ldrb) : ArmOpcodeKind::Strb;
            else if (size == 1u) d.kind = load ? (sign_ext ? ArmOpcodeKind::Ldrsh : ArmOpcodeKind::Ldrh) : ArmOpcodeKind::Strh;
            else if (size == 2u) d.kind = load ? ArmOpcodeKind::Ldr : ArmOpcodeKind::Str;
            if (u_imm12) {
                d.uses_imm = true;
                d.imm = hw2 & 0xFFFu;
                d.pre_index = true;
                d.add_offset = true;
            } else if (d.rn == 15u && load) {
                d.uses_imm = true;
                d.imm = hw2 & 0xFFFu;
                d.pre_index = true;
                d.add_offset = ((hw1 >> 7u) & 1u) != 0u;
            } else if ((hw2 & 0x0800u) != 0u) {
                d.uses_imm = true;
                d.imm = hw2 & 0xFFu;
                d.pre_index = ((hw2 >> 10u) & 1u) != 0u;
                d.add_offset = ((hw2 >> 9u) & 1u) != 0u;
                d.writeback = ((hw2 >> 8u) & 1u) != 0u;
            } else {
                d.uses_reg_offset = true;
                d.rm = static_cast<std::uint8_t>(hw2 & 0xFu);
                d.shift_type = ShiftType::Lsl;
                d.shift_amount = static_cast<std::uint8_t>((hw2 >> 4u) & 3u);
            }
            if (load && d.rd == 15u) d.is_indirect_branch = true;
            return d;
        }

        // Thumb-2 MRC p15 (op1 == 3, (hw1 & 0x0FF0) == 0x0E10)
        if ((hw1 & 0xEFF0u) == 0xEE10u && ((hw2 >> 8u) & 0xFu) == 15u && ((hw2 >> 4u) & 1u) == 1u) {
            d.kind = ArmOpcodeKind::Mrc;
            d.coproc = 15u;
            d.opc1 = static_cast<std::uint8_t>((hw1 >> 5u) & 7u);
            d.crn = static_cast<std::uint8_t>(hw1 & 0xFu);
            d.rd = static_cast<std::uint8_t>((hw2 >> 12u) & 0xFu);
            d.opc2 = static_cast<std::uint8_t>((hw2 >> 5u) & 7u);
            d.crm = static_cast<std::uint8_t>(hw2 & 0xFu);
            return d;
        }

        return d;
    }

    // 16-bit Thumb-1 instructions
    d.byte_length = 2u;
    d.raw = hw1;

    // 000x: Shift / Add / Sub (000x xxxx xxxx xxxx)
    if ((hw1 >> 13u) == 0u) {
        const std::uint32_t op = (hw1 >> 11u) & 3u;
        if (op < 3u) {
            const std::uint32_t imm5 = (hw1 >> 6u) & 0x1Fu;
            d.kind = ArmOpcodeKind::Mov;
            d.set_flags = true;
            d.rd = static_cast<std::uint8_t>(hw1 & 7u);
            d.rm = static_cast<std::uint8_t>((hw1 >> 3u) & 7u);
            d.shift_type = static_cast<ShiftType>(op);
            d.shift_amount = static_cast<std::uint8_t>(imm5 == 0u && op != 0u ? 32u : imm5);
            return d;
        }
        const std::uint32_t subop = (hw1 >> 9u) & 7u;
        if (subop == 4u || subop == 5u) {
            d.kind = (subop == 4u) ? ArmOpcodeKind::Add : ArmOpcodeKind::Sub;
            d.set_flags = true;
            d.rd = static_cast<std::uint8_t>(hw1 & 7u);
            d.rn = static_cast<std::uint8_t>((hw1 >> 3u) & 7u);
            d.rm = static_cast<std::uint8_t>((hw1 >> 6u) & 7u);
            return d;
        }
        if (subop == 6u || subop == 7u) {
            d.kind = (subop == 6u) ? ArmOpcodeKind::Add : ArmOpcodeKind::Sub;
            d.set_flags = true;
            d.uses_imm = true;
            d.rd = static_cast<std::uint8_t>(hw1 & 7u);
            d.rn = static_cast<std::uint8_t>((hw1 >> 3u) & 7u);
            d.imm = (hw1 >> 6u) & 7u;
            return d;
        }
    }

    // 001x: MOV / CMP / ADD / SUB #imm8 (001x xxxx xxxx xxxx)
    if ((hw1 >> 13u) == 1u) {
        const std::uint32_t op8 = (hw1 >> 11u) & 3u;
        const std::uint8_t rdn = static_cast<std::uint8_t>((hw1 >> 8u) & 7u);
        d.uses_imm = true;
        d.imm = hw1 & 0xFFu;
        d.set_flags = true;
        if (op8 == 0u) { d.kind = ArmOpcodeKind::Mov; d.rd = rdn; }
        else if (op8 == 1u) { d.kind = ArmOpcodeKind::Cmp; d.rn = rdn; }
        else if (op8 == 2u) { d.kind = ArmOpcodeKind::Add; d.rd = rdn; d.rn = rdn; }
        else { d.kind = ArmOpcodeKind::Sub; d.rd = rdn; d.rn = rdn; }
        return d;
    }

    // 010000: Data processing (register)
    if ((hw1 >> 10u) == 0x10u) {
        const std::uint32_t dp = (hw1 >> 6u) & 0xFu;
        d.rd = static_cast<std::uint8_t>(hw1 & 7u);
        d.rn = d.rd;
        d.rm = static_cast<std::uint8_t>((hw1 >> 3u) & 7u);
        d.set_flags = true;
        switch (dp) {
        case 0x0u: d.kind = ArmOpcodeKind::And; break;
        case 0x1u: d.kind = ArmOpcodeKind::Eor; break;
        case 0x2u: d.kind = ArmOpcodeKind::Mov; d.shift_type = ShiftType::Lsl; d.uses_reg_shift = true; d.rs = d.rm; d.rm = d.rd; break;
        case 0x3u: d.kind = ArmOpcodeKind::Mov; d.shift_type = ShiftType::Lsr; d.uses_reg_shift = true; d.rs = d.rm; d.rm = d.rd; break;
        case 0x4u: d.kind = ArmOpcodeKind::Mov; d.shift_type = ShiftType::Asr; d.uses_reg_shift = true; d.rs = d.rm; d.rm = d.rd; break;
        case 0x5u: d.kind = ArmOpcodeKind::Adc; break;
        case 0x6u: d.kind = ArmOpcodeKind::Sbc; break;
        case 0x7u: d.kind = ArmOpcodeKind::Mov; d.shift_type = ShiftType::Ror; d.uses_reg_shift = true; d.rs = d.rm; d.rm = d.rd; break;
        case 0x8u: d.kind = ArmOpcodeKind::Tst; break;
        case 0x9u: d.kind = ArmOpcodeKind::Rsb; d.uses_imm = true; d.imm = 0u; d.rn = d.rm; break;
        case 0xAu: d.kind = ArmOpcodeKind::Cmp; break;
        case 0xBu: d.kind = ArmOpcodeKind::Cmn; break;
        case 0xCu: d.kind = ArmOpcodeKind::Orr; break;
        case 0xDu: d.kind = ArmOpcodeKind::Mul; break;
        case 0xEu: d.kind = ArmOpcodeKind::Bic; break;
        case 0xFu: d.kind = ArmOpcodeKind::Mvn; break;
        }
        return d;
    }

    // 010001: Special data & BX/BLX
    if ((hw1 >> 10u) == 0x11u) {
        const std::uint32_t op = (hw1 >> 8u) & 3u;
        const std::uint8_t rd = static_cast<std::uint8_t>(((hw1 >> 4u) & 8u) | (hw1 & 7u));
        const std::uint8_t rm = static_cast<std::uint8_t>((hw1 >> 3u) & 0xFu);
        if (op == 0u) { d.kind = ArmOpcodeKind::Add; d.rd = rd; d.rn = rd; d.rm = rm; return d; }
        if (op == 1u) { d.kind = ArmOpcodeKind::Cmp; d.rn = rd; d.rm = rm; d.set_flags = true; return d; }
        if (op == 2u) {
            d.kind = ArmOpcodeKind::Mov;
            d.rd = rd;
            d.rm = rm;
            if (rd == 15u && rm == 14u) {
                d.is_return = true;
                d.is_unconditional_branch = true;
            } else if (rd == 15u) {
                d.is_indirect_branch = true;
            }
            return d;
        }
        if (op == 3u) {
            const bool link = ((hw1 >> 7u) & 1u) != 0u;
            d.kind = link ? ArmOpcodeKind::BlxReg : ArmOpcodeKind::Bx;
            d.rm = rm;
            d.is_call = link;
            d.is_return = (!link && rm == 14u);
            d.is_indirect_branch = (link || rm != 14u);
            d.is_unconditional_branch = !link;
            return d;
        }
    }

    // 01001: LDR Rt, [PC, #imm8*4]
    if ((hw1 >> 11u) == 0x09u) {
        d.kind = ArmOpcodeKind::Ldr;
        d.rd = static_cast<std::uint8_t>((hw1 >> 8u) & 7u);
        d.rn = 15u;
        d.uses_imm = true;
        d.imm = (hw1 & 0xFFu) << 2u;
        return d;
    }

    // 0101: Load/store register offset
    if ((hw1 >> 12u) == 0x05u) {
        const std::uint32_t op = (hw1 >> 9u) & 7u;
        d.rd = static_cast<std::uint8_t>(hw1 & 7u);
        d.rn = static_cast<std::uint8_t>((hw1 >> 3u) & 7u);
        d.rm = static_cast<std::uint8_t>((hw1 >> 6u) & 7u);
        d.uses_reg_offset = true;
        switch (op) {
        case 0u: d.kind = ArmOpcodeKind::Str; break;
        case 1u: d.kind = ArmOpcodeKind::Strh; break;
        case 2u: d.kind = ArmOpcodeKind::Strb; break;
        case 3u: d.kind = ArmOpcodeKind::Ldrsb; break;
        case 4u: d.kind = ArmOpcodeKind::Ldr; break;
        case 5u: d.kind = ArmOpcodeKind::Ldrh; break;
        case 6u: d.kind = ArmOpcodeKind::Ldrb; break;
        case 7u: d.kind = ArmOpcodeKind::Ldrsh; break;
        }
        return d;
    }

    // 011 / 1000: Load/store immediate
    if ((hw1 >> 13u) == 0x03u || (hw1 >> 12u) == 0x08u) {
        const std::uint32_t top4 = hw1 >> 12u;
        const bool load = ((hw1 >> 11u) & 1u) != 0u;
        d.rd = static_cast<std::uint8_t>(hw1 & 7u);
        d.rn = static_cast<std::uint8_t>((hw1 >> 3u) & 7u);
        d.uses_imm = true;
        const std::uint32_t imm5 = (hw1 >> 6u) & 0x1Fu;
        if (top4 == 6u) { d.kind = load ? ArmOpcodeKind::Ldr : ArmOpcodeKind::Str; d.imm = imm5 << 2u; }
        else if (top4 == 7u) { d.kind = load ? ArmOpcodeKind::Ldrb : ArmOpcodeKind::Strb; d.imm = imm5; }
        else { d.kind = load ? ArmOpcodeKind::Ldrh : ArmOpcodeKind::Strh; d.imm = imm5 << 1u; }
        return d;
    }

    // 1001: Load/store SP-relative
    if ((hw1 >> 12u) == 0x09u) {
        const bool load = ((hw1 >> 11u) & 1u) != 0u;
        d.kind = load ? ArmOpcodeKind::Ldr : ArmOpcodeKind::Str;
        d.rd = static_cast<std::uint8_t>((hw1 >> 8u) & 7u);
        d.rn = 13u;
        d.uses_imm = true;
        d.imm = (hw1 & 0xFFu) << 2u;
        return d;
    }

    // 1010: ADR / ADD SP
    if ((hw1 >> 12u) == 0x0Au) {
        const bool sp = ((hw1 >> 11u) & 1u) != 0u;
        d.kind = ArmOpcodeKind::Add;
        d.rd = static_cast<std::uint8_t>((hw1 >> 8u) & 7u);
        d.rn = sp ? 13u : 15u;
        d.uses_imm = true;
        d.imm = (hw1 & 0xFFu) << 2u;
        return d;
    }

    // 1011: Misc 16-bit (ADD/SUB SP, CBZ/CBNZ, SXTH/UXTB, PUSH/POP, IT, NOP)
    if ((hw1 >> 12u) == 0x0Bu) {
        if ((hw1 & 0xFF00u) == 0xB000u) {
            d.kind = ((hw1 >> 7u) & 1u) != 0u ? ArmOpcodeKind::Sub : ArmOpcodeKind::Add;
            d.rd = 13u;
            d.rn = 13u;
            d.uses_imm = true;
            d.imm = (hw1 & 0x7Fu) << 2u;
            return d;
        }
        if ((hw1 & 0xF500u) == 0xB100u) {
            // CBZ / CBNZ
            const bool nz = ((hw1 >> 11u) & 1u) != 0u;
            d.kind = nz ? ArmOpcodeKind::Cbnz : ArmOpcodeKind::Cbz;
            d.rn = static_cast<std::uint8_t>(hw1 & 7u);
            const std::uint32_t i = (hw1 >> 9u) & 1u;
            const std::uint32_t imm5 = (hw1 >> 3u) & 0x1Fu;
            d.target_address = address + 4u + ((i << 6u) | (imm5 << 1u));
            d.target_mode = IsaMode::Thumb;
            d.has_branch_target = true;
            return d;
        }
        if ((hw1 & 0xFE00u) == 0xB400u) {
            // PUSH
            d.kind = ArmOpcodeKind::Stm;
            d.rn = 13u;
            d.pre_index = true;
            d.add_offset = false;
            d.writeback = true;
            d.reg_list = static_cast<std::uint16_t>((hw1 & 0xFFu) | (((hw1 >> 8u) & 1u) << 14u));
            return d;
        }
        if ((hw1 & 0xFE00u) == 0xBC00u) {
            // POP
            d.kind = ArmOpcodeKind::Ldm;
            d.rn = 13u;
            d.pre_index = false;
            d.add_offset = true;
            d.writeback = true;
            d.reg_list = static_cast<std::uint16_t>((hw1 & 0xFFu) | (((hw1 >> 8u) & 1u) << 15u));
            if ((d.reg_list & (1u << 15u)) != 0u) {
                d.is_return = true;
                d.is_unconditional_branch = true;
            }
            return d;
        }
        if ((hw1 & 0xFF00u) == 0xB200u) {
            const std::uint32_t sub = (hw1 >> 6u) & 3u;
            d.rd = static_cast<std::uint8_t>(hw1 & 7u);
            d.rm = static_cast<std::uint8_t>((hw1 >> 3u) & 7u);
            if (sub == 0u) d.kind = ArmOpcodeKind::Sxth;
            else if (sub == 1u) d.kind = ArmOpcodeKind::Sxtb;
            else if (sub == 2u) d.kind = ArmOpcodeKind::Uxth;
            else d.kind = ArmOpcodeKind::Uxtb;
            return d;
        }
        if ((hw1 & 0xFF00u) == 0xBA00u) {
            const std::uint32_t sub = (hw1 >> 6u) & 3u;
            d.rd = static_cast<std::uint8_t>(hw1 & 7u);
            d.rm = static_cast<std::uint8_t>((hw1 >> 3u) & 7u);
            d.kind = (sub == 1u) ? ArmOpcodeKind::Rev16 : ArmOpcodeKind::Rev;
            return d;
        }
        if ((hw1 & 0xFF00u) == 0xBF00u) {
            if ((hw1 & 0x000Fu) == 0u) {
                d.kind = ArmOpcodeKind::Nop;
            } else {
                d.kind = ArmOpcodeKind::It;
                d.it_firstcond = static_cast<std::uint8_t>((hw1 >> 4u) & 0xFu);
                d.it_mask = static_cast<std::uint8_t>(hw1 & 0xFu);
            }
            return d;
        }
    }

    // 1100: LDMIA / STMIA
    if ((hw1 >> 12u) == 0x0Cu) {
        const bool load = ((hw1 >> 11u) & 1u) != 0u;
        d.kind = load ? ArmOpcodeKind::Ldm : ArmOpcodeKind::Stm;
        d.rn = static_cast<std::uint8_t>((hw1 >> 8u) & 7u);
        d.reg_list = hw1 & 0xFFu;
        d.pre_index = false;
        d.add_offset = true;
        d.writeback = load ? ((d.reg_list & (1u << d.rn)) == 0u) : true;
        return d;
    }

    // 1101: Conditional B<cond> or SVC
    if ((hw1 >> 12u) == 0x0Du) {
        const std::uint32_t cond = (hw1 >> 8u) & 0xFu;
        if (cond == 0xFu) {
            d.kind = ArmOpcodeKind::Svc;
            d.imm = hw1 & 0xFFu;
            return d;
        }
        if (cond != 0xEu) {
            d.kind = ArmOpcodeKind::B;
            d.cond = static_cast<ArmCondition>(cond);
            const std::int32_t off = sign_extend(hw1 & 0xFFu, 8) << 1;
            d.target_address = static_cast<std::uint32_t>(static_cast<std::int32_t>(address + 4u) + off);
            d.target_mode = IsaMode::Thumb;
            d.has_branch_target = true;
            return d;
        }
        return d;
    }

    // 11100: Unconditional B
    if ((hw1 >> 11u) == 0x1Cu) {
        d.kind = ArmOpcodeKind::B;
        const std::int32_t off = sign_extend(hw1 & 0x7FFu, 11) << 1;
        d.target_address = static_cast<std::uint32_t>(static_cast<std::int32_t>(address + 4u) + off);
        d.target_mode = IsaMode::Thumb;
        d.has_branch_target = true;
        d.is_unconditional_branch = true;
        return d;
    }

    return d;
}

} // namespace vitarecomp
