#pragma once

#include <cstdint>
#include <string>

namespace vitarecomp {

enum class IsaMode : std::uint8_t {
    Arm = 0,
    Thumb = 1,
};

enum class ArmCondition : std::uint8_t {
    Eq = 0, Ne = 1, Cs = 2, Cc = 3,
    Mi = 4, Pl = 5, Vs = 6, Vc = 7,
    Hi = 8, Ls = 9, Ge = 10, Lt = 11,
    Gt = 12, Le = 13, Al = 14, Nv = 15,
};

enum class ArmOpcodeKind {
    Undef,
    Nop,
    Svc,
    // Data processing
    And, Eor, Sub, Rsb, Add, Adc, Sbc, Rsc,
    Tst, Teq, Cmp, Cmn, Orr, Orn, Mov, Bic, Mvn,
    Movw, Movt,
    // Multiply / Divide
    Mul, Mla, Mls, Umull, Smull, Udiv, Sdiv,
    // Bit / extension / misc
    Clz, Rev, Rev16, Ubfx, Sbfx, Bfi, Bfc, Uxtb, Uxth, Sxtb, Sxth, Ssat, Usat,
    // Branches & IT
    B, Bl, Bx, BlxReg, BlxImm, Cbz, Cbnz, Tbb, Tbh, It,
    // Single-register Load / Store
    Ldr, Ldrb, Ldrh, Ldrsb, Ldrsh,
    Str, Strb, Strh,
    Ldrd, Strd,
    // Multiple-register Load / Store
    Ldm, Stm,
    // Synchronization & barriers
    Ldrex, Strex, Dmb, Dsb, Isb,
    // System / coprocessor
    Mrc, Mrs, Msr,
    // VFPv3 & NEON subset
    Vldr, Vstr, Vldm, Vstm, Vmov, VmovCore, Vadd, Vsub, Vmul, Vdiv,
    Vmla, Vmls, Vnmla, Vnmls, Vnmul, Vabs, Vneg, Vsqrt, Vcmp, Vmrs, Vcvt,
    Neon,
};

enum class ShiftType : std::uint8_t {
    Lsl = 0,
    Lsr = 1,
    Asr = 2,
    Ror = 3,
    Rrx = 4,
};

struct DecodedArmInsn {
    std::uint32_t address{};       // Even virtual address of instruction
    std::uint32_t raw{};           // 16-bit (in lower half) or 32-bit encoding
    std::uint8_t byte_length{4};   // 2 or 4
    IsaMode mode{IsaMode::Arm};
    ArmOpcodeKind kind{ArmOpcodeKind::Undef};
    ArmCondition cond{ArmCondition::Al};

    bool set_flags{false};
    bool is_thumb32{false};
    bool uses_imm{false};
    bool uses_reg_offset{false};
    bool uses_reg_shift{false};
    bool pre_index{true};
    bool add_offset{true};
    bool writeback{false};
    bool is_double{false}; // VFP F64 vs F32

    std::uint8_t rd{0};
    std::uint8_t rn{0};
    std::uint8_t rm{0};
    std::uint8_t rs{0};
    std::uint8_t rt2{0}; // For LDRD/STRD/UMULL/SMULL
    std::uint16_t reg_list{0};

    std::uint32_t imm{0};
    std::int32_t signed_imm{0};
    ShiftType shift_type{ShiftType::Lsl};
    std::uint8_t shift_amount{0};

    // Branch / PC-relative metadata
    std::uint32_t target_address{0};
    IsaMode target_mode{IsaMode::Arm};
    bool has_branch_target{false};
    bool is_call{false};
    bool is_return{false};
    bool is_unconditional_branch{false};
    bool is_indirect_branch{false};

    // IT block metadata (for Thumb IT)
    std::uint8_t it_firstcond{0};
    std::uint8_t it_mask{0};
    bool inside_it{false};

    // VFP/NEON extra metadata
    bool vfp_to_arm{false};
    bool vfp_cmp_zero{false};
    bool vfp_cmp_quiet{false};
    bool vfp_scalar_lane{false};
    std::uint8_t vfp_lane{0};
    std::uint8_t vfp_cvt_op{0};

    // Coprocessor MRC metadata
    std::uint8_t coproc{0};
    std::uint8_t opc1{0};
    std::uint8_t crn{0};
    std::uint8_t crm{0};
    std::uint8_t opc2{0};
};

[[nodiscard]] DecodedArmInsn decode_arm32(std::uint32_t address, std::uint32_t word);
[[nodiscard]] DecodedArmInsn decode_thumb(std::uint32_t address, std::uint16_t hw1, std::uint16_t hw2 = 0);
[[nodiscard]] bool is_thumb32_prefix(std::uint16_t hw1) noexcept;
[[nodiscard]] const char *opcode_name(ArmOpcodeKind kind) noexcept;

} // namespace vitarecomp
