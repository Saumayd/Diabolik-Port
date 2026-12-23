#include "vitarecomp/arm_decoder.hpp"
#include "vitarecomp/common.hpp"
#include "vitarecomp/program_analysis.hpp"
#include "vitarecomp/vita_elf.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <set>
#include <sstream>
#include <unordered_map>
#include <vector>

namespace {

std::string safe_ident(const std::string &name, std::uint32_t addr) {
    std::string out;
    for (char c : name) {
        out += (std::isalnum(static_cast<unsigned char>(c)) || c == '_') ? c : '_';
    }
    if (out.empty() || std::isdigit(static_cast<unsigned char>(out.front()))) {
        out = "fn_" + vitarecomp::hex32(addr).substr(2) + "_" + out;
    }
    return out;
}

std::uint32_t pc_read_value(const vitarecomp::DecodedArmInsn &d) noexcept {
    if (d.mode == vitarecomp::IsaMode::Arm) return d.address + 8u;
    return (d.address + 4u) & ~3u;
}

std::string read_reg(const vitarecomp::DecodedArmInsn &d, std::uint8_t r) {
    if (r == 15u) return std::to_string(pc_read_value(d)) + "u";
    return "ctx.gpr[" + std::to_string(r) + "]";
}

std::string emit_shifted_rm(const vitarecomp::DecodedArmInsn &d) {
    const std::string rm = read_reg(d, d.rm);
    if (d.uses_reg_shift) {
        const std::string rs = "(" + read_reg(d, d.rs) + " & 0xFFu)";
        switch (d.shift_type) {
        case vitarecomp::ShiftType::Lsl:
            return "((" + rs + " >= 32u) ? 0u : ((" + rm + ") << " + rs + "))";
        case vitarecomp::ShiftType::Lsr:
            return "((" + rs + " >= 32u) ? 0u : ((" + rm + ") >> " + rs + "))";
        case vitarecomp::ShiftType::Asr:
            return "(static_cast<std::uint32_t>(static_cast<std::int32_t>(" + rm + ") >> ((" + rs + " >= 32u) ? 31u : " + rs + ")))";
        case vitarecomp::ShiftType::Ror:
            return "vitarecomp::ror32(" + rm + ", " + rs + ")";
        default:
            return rm;
        }
    }
    if (d.shift_amount == 0u && d.shift_type == vitarecomp::ShiftType::Lsl) return rm;
    const std::uint32_t amt = d.shift_amount;
    switch (d.shift_type) {
    case vitarecomp::ShiftType::Lsl:
        return amt >= 32u ? "0u" : "((" + rm + ") << " + std::to_string(amt) + "u)";
    case vitarecomp::ShiftType::Lsr:
        return amt >= 32u ? "0u" : "((" + rm + ") >> " + std::to_string(amt) + "u)";
    case vitarecomp::ShiftType::Asr:
        return amt >= 32u ? "(static_cast<std::uint32_t>(static_cast<std::int32_t>(" + rm + ") >> 31))"
                          : "(static_cast<std::uint32_t>(static_cast<std::int32_t>(" + rm + ") >> " + std::to_string(amt) + "))";
    case vitarecomp::ShiftType::Ror:
        return "vitarecomp::ror32(" + rm + ", " + std::to_string(amt) + "u)";
    case vitarecomp::ShiftType::Rrx:
        return "((static_cast<std::uint32_t>(ctx.c ? 1u : 0u) << 31u) | ((" + rm + ") >> 1u))";
    }
    return rm;
}

std::string emit_operand2(const vitarecomp::DecodedArmInsn &d) {
    if (d.uses_imm) return std::to_string(d.imm) + "u";
    return emit_shifted_rm(d);
}

std::string emit_ea(const vitarecomp::DecodedArmInsn &d) {
    const std::string base = read_reg(d, d.rn);
    const std::string off = d.uses_imm ? (std::to_string(d.imm) + "u") : emit_shifted_rm(d);
    if (!d.pre_index) return base;
    return d.add_offset ? ("(" + base + " + " + off + ")") : ("(" + base + " - " + off + ")");
}

// Extract the condition code from IT state (IT[7:4]).
[[nodiscard]] inline std::uint8_t it_condition_from_state(std::uint8_t it_state) noexcept {
    return static_cast<std::uint8_t>((it_state >> 4u) & 0xFu);
}

// Advance ARMv7 ITSTATE after executing an instruction inside an IT block.
inline void it_advance_state(std::uint8_t &it_state) noexcept {
    if ((it_state & 0x07u) == 0u) {
        it_state = 0u;
    } else {
        const std::uint8_t low5 = static_cast<std::uint8_t>((it_state << 1u) & 0x1Fu);
        it_state = static_cast<std::uint8_t>((it_state & 0xE0u) | low5);
    }
}

void emit_post_writeback(std::ostringstream &out, const vitarecomp::DecodedArmInsn &d, const std::string &pad) {
    if ((!d.pre_index || d.writeback) && d.rn != 15u) {
        const std::string base = "ctx.gpr[" + std::to_string(d.rn) + "]";
        const std::string off = d.uses_imm ? (std::to_string(d.imm) + "u") : emit_shifted_rm(d);
        out << pad << base << " = " << base << (d.add_offset ? " + " : " - ") << off << ";\n";
    }
}

void emit_instruction(std::ostringstream &out, const vitarecomp::AnalyzedFunction &fn, const vitarecomp::DecodedArmInsn &d,
    const std::unordered_map<std::uint32_t, std::pair<std::uint32_t, vitarecomp::VitaImport>> &import_slots,
    std::uint8_t &it_state) {
    if (fn.block_starts.contains(d.address)) {
        out << "    L_" << vitarecomp::hex32(d.address).substr(2) << ":\n";
    }

    // Determine condition to use: IT block condition takes priority over instruction encoding.
    std::uint8_t cond = static_cast<std::uint8_t>(d.cond);
    const bool in_it_block = it_state != 0u;
    if (in_it_block) {
        cond = it_condition_from_state(it_state);
    }
    const bool conditional = (cond != static_cast<std::uint8_t>(vitarecomp::ArmCondition::Al) && cond != static_cast<std::uint8_t>(vitarecomp::ArmCondition::Nv));
    if (conditional) {
        out << "    if (ctx.condition_passed(" << static_cast<unsigned>(cond) << "u)) {\n";
    }

    const std::string pad = conditional ? "        " : "    ";
    const auto op2 = emit_operand2(d);
    const bool update_flags = d.set_flags && !in_it_block;

    switch (d.kind) {
    case vitarecomp::ArmOpcodeKind::Nop:
    case vitarecomp::ArmOpcodeKind::Dmb:
    case vitarecomp::ArmOpcodeKind::Dsb:
    case vitarecomp::ArmOpcodeKind::Isb:
        out << pad << "// " << vitarecomp::opcode_name(d.kind) << " @ " << vitarecomp::hex32(d.address) << "\n";
        break;

    case vitarecomp::ArmOpcodeKind::It:
        out << pad << "// " << vitarecomp::opcode_name(d.kind) << " @ " << vitarecomp::hex32(d.address) << "\n";
        it_state = static_cast<std::uint8_t>(((d.it_firstcond & 0xFu) << 4u) | (d.it_mask & 0x0Fu));
        break;

    case vitarecomp::ArmOpcodeKind::Svc:
        out << pad << "runtime.svc(" << vitarecomp::hex32(d.address) << "u, " << d.imm << "u, ctx);\n";
        break;

    case vitarecomp::ArmOpcodeKind::Mov:
        out << pad << "{ const std::uint32_t v = " << op2 << "; ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = v;";
        if (update_flags) out << " ctx.set_nz(v);";
        out << " }\n";
        if (d.is_return) out << pad << "ctx.branch_exchange(ctx.lr()); return;\n";
        else if (d.is_indirect_branch) out << pad << "runtime.dispatch_call(ctx.gpr[15], ctx); return;\n";
        break;

    case vitarecomp::ArmOpcodeKind::Mvn:
        out << pad << "{ const std::uint32_t v = ~(" << op2 << "); ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = v;";
        if (update_flags) out << " ctx.set_nz(v);";
        out << " }\n";
        break;

    case vitarecomp::ArmOpcodeKind::Movw:
        out << pad << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = " << d.imm << "u;\n";
        break;

    case vitarecomp::ArmOpcodeKind::Movt:
        out << pad << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = (ctx.gpr[" << static_cast<unsigned>(d.rd)
            << "] & 0x0000FFFFu) | (" << d.imm << "u << 16u);\n";
        break;

    case vitarecomp::ArmOpcodeKind::Add:
    case vitarecomp::ArmOpcodeKind::Adc: {
        const std::string cin = (d.kind == vitarecomp::ArmOpcodeKind::Adc) ? " + (ctx.c ? 1ull : 0ull)" : "";
        out << pad << "{ const std::uint32_t a = " << read_reg(d, d.rn) << "; const std::uint32_t b = " << op2
            << "; const std::uint64_t s = static_cast<std::uint64_t>(a) + b" << cin
            << "; const std::uint32_t r = static_cast<std::uint32_t>(s); ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = r;";
        if (update_flags) {
            out << " ctx.set_nz(r); ctx.c = (s >> 32u) != 0ull; "
                << "ctx.v = (((a ^ b) & 0x80000000u) == 0u) && (((a ^ r) & 0x80000000u) != 0u);";
        }
        out << " }\n";
        break;
    }

    case vitarecomp::ArmOpcodeKind::Sub:
    case vitarecomp::ArmOpcodeKind::Sbc: {
        const std::string bin = (d.kind == vitarecomp::ArmOpcodeKind::Sbc) ? " + (ctx.c ? 0ull : 1ull)" : "";
        out << pad << "{ const std::uint32_t a = " << read_reg(d, d.rn) << "; const std::uint32_t b = " << op2
            << "; const std::uint64_t rhs = static_cast<std::uint64_t>(b)" << bin
            << "; const std::uint32_t r = static_cast<std::uint32_t>(static_cast<std::uint64_t>(a) - rhs); "
            << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = r;";
        if (update_flags) {
            out << " ctx.set_nz(r); ctx.c = (static_cast<std::uint64_t>(a) >= rhs); "
                << "ctx.v = (((a ^ b) & 0x80000000u) != 0u) && (((a ^ r) & 0x80000000u) != 0u);";
        }
        out << " }\n";
        break;
    }

    case vitarecomp::ArmOpcodeKind::Rsb:
    case vitarecomp::ArmOpcodeKind::Rsc: {
        const std::string bin = (d.kind == vitarecomp::ArmOpcodeKind::Rsc) ? " + (ctx.c ? 0ull : 1ull)" : "";
        out << pad << "{ const std::uint32_t a = " << op2 << "; const std::uint32_t b = " << read_reg(d, d.rn)
            << "; const std::uint64_t rhs = static_cast<std::uint64_t>(b)" << bin
            << "; const std::uint32_t r = static_cast<std::uint32_t>(static_cast<std::uint64_t>(a) - rhs); "
            << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = r;";
        if (update_flags) {
            out << " ctx.set_nz(r); ctx.c = (static_cast<std::uint64_t>(a) >= rhs); "
                << "ctx.v = (((a ^ b) & 0x80000000u) != 0u) && (((a ^ r) & 0x80000000u) != 0u);";
        }
        out << " }\n";
        break;
    }

    case vitarecomp::ArmOpcodeKind::Cmp:
        out << pad << "{ const std::uint32_t a = " << read_reg(d, d.rn) << "; const std::uint32_t b = " << op2
            << "; const std::uint32_t r = a - b; ctx.set_nz(r); ctx.c = (a >= b); "
            << "ctx.v = (((a ^ b) & 0x80000000u) != 0u) && (((a ^ r) & 0x80000000u) != 0u); }\n";
        break;

    case vitarecomp::ArmOpcodeKind::Cmn:
        out << pad << "{ const std::uint32_t a = " << read_reg(d, d.rn) << "; const std::uint32_t b = " << op2
            << "; const std::uint64_t s = static_cast<std::uint64_t>(a) + b; const std::uint32_t r = static_cast<std::uint32_t>(s); "
            << "ctx.set_nz(r); ctx.c = (s >> 32u) != 0ull; "
            << "ctx.v = (((a ^ b) & 0x80000000u) == 0u) && (((a ^ r) & 0x80000000u) != 0u); }\n";
        break;

    case vitarecomp::ArmOpcodeKind::And:
    case vitarecomp::ArmOpcodeKind::Orr:
    case vitarecomp::ArmOpcodeKind::Orn:
    case vitarecomp::ArmOpcodeKind::Eor:
    case vitarecomp::ArmOpcodeKind::Bic: {
        const char *op_str = d.kind == vitarecomp::ArmOpcodeKind::And ? " & "
                             : d.kind == vitarecomp::ArmOpcodeKind::Orr ? " | "
                             : d.kind == vitarecomp::ArmOpcodeKind::Orn ? " | ~"
                             : d.kind == vitarecomp::ArmOpcodeKind::Eor ? " ^ " : " & ~";
        out << pad << "{ const std::uint32_t r = " << read_reg(d, d.rn) << op_str << "(" << op2 << "); "
            << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = r;";
        if (update_flags) out << " ctx.set_nz(r);";
        out << " }\n";
        break;
    }

    case vitarecomp::ArmOpcodeKind::Tst:
        out << pad << "ctx.set_nz(" << read_reg(d, d.rn) << " & (" << op2 << "));\n";
        break;

    case vitarecomp::ArmOpcodeKind::Teq:
        out << pad << "ctx.set_nz(" << read_reg(d, d.rn) << " ^ (" << op2 << "));\n";
        break;

    case vitarecomp::ArmOpcodeKind::Mul:
        out << pad << "{ const std::uint32_t r = " << read_reg(d, d.rn) << " * " << read_reg(d, d.rm) << "; "
            << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = r;";
        if (update_flags) out << " ctx.set_nz(r);";
        out << " }\n";
        break;

    case vitarecomp::ArmOpcodeKind::Mla:
        out << pad << "{ const std::uint32_t r = " << read_reg(d, d.rn) << " * " << read_reg(d, d.rm) << " + "
            << read_reg(d, d.rt2) << "; ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = r;";
        if (update_flags) out << " ctx.set_nz(r);";
        out << " }\n";
        break;

    case vitarecomp::ArmOpcodeKind::Mls:
        out << pad << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = " << read_reg(d, d.rt2) << " - ("
            << read_reg(d, d.rn) << " * " << read_reg(d, d.rm) << ");\n";
        break;

    case vitarecomp::ArmOpcodeKind::Umull:
        out << pad << "{ const std::uint64_t r = static_cast<std::uint64_t>(" << read_reg(d, d.rn)
            << ") * static_cast<std::uint64_t>(" << read_reg(d, d.rm) << "); ctx.gpr["
            << static_cast<unsigned>(d.rt2) << "] = static_cast<std::uint32_t>(r); ctx.gpr["
            << static_cast<unsigned>(d.rd) << "] = static_cast<std::uint32_t>(r >> 32u);";
        if (update_flags) out << " ctx.set_nz64(r);";
        out << " }\n";
        break;

    case vitarecomp::ArmOpcodeKind::Smull:
        out << pad << "{ const std::int64_t r = static_cast<std::int64_t>(static_cast<std::int32_t>(" << read_reg(d, d.rn)
            << ")) * static_cast<std::int64_t>(static_cast<std::int32_t>(" << read_reg(d, d.rm) << ")); ctx.gpr["
            << static_cast<unsigned>(d.rt2) << "] = static_cast<std::uint32_t>(r); ctx.gpr["
            << static_cast<unsigned>(d.rd) << "] = static_cast<std::uint32_t>(static_cast<std::uint64_t>(r) >> 32u);";
        if (update_flags) out << " ctx.set_nz64(static_cast<std::uint64_t>(r));";
        out << " }\n";
        break;

    case vitarecomp::ArmOpcodeKind::Udiv:
        out << pad << "{ const std::uint32_t d_v = " << read_reg(d, d.rm) << "; ctx.gpr["
            << static_cast<unsigned>(d.rd) << "] = (d_v == 0u) ? 0u : (" << read_reg(d, d.rn) << " / d_v); }\n";
        break;

    case vitarecomp::ArmOpcodeKind::Sdiv:
        out << pad << "{ const std::int32_t n_v = static_cast<std::int32_t>(" << read_reg(d, d.rn)
            << "); const std::int32_t d_v = static_cast<std::int32_t>(" << read_reg(d, d.rm)
            << "); ctx.gpr[" << static_cast<unsigned>(d.rd)
            << "] = (d_v == 0) ? 0u : ((n_v == INT32_MIN && d_v == -1) ? static_cast<std::uint32_t>(INT32_MIN) : static_cast<std::uint32_t>(n_v / d_v)); }\n";
        break;

    case vitarecomp::ArmOpcodeKind::Clz:
        out << pad << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = static_cast<std::uint32_t>(std::countl_zero("
            << read_reg(d, d.rm) << "));\n";
        break;

    case vitarecomp::ArmOpcodeKind::Rev:
        out << pad << "{ const std::uint32_t x = " << read_reg(d, d.rm)
            << "; ctx.gpr[" << static_cast<unsigned>(d.rd)
            << "] = ((x >> 24u) & 0xFFu) | ((x >> 8u) & 0xFF00u) | ((x & 0xFF00u) << 8u) | ((x & 0xFFu) << 24u); }\n";
        break;

    case vitarecomp::ArmOpcodeKind::Rev16:
        out << pad << "{ const std::uint32_t x = " << read_reg(d, d.rm)
            << "; ctx.gpr[" << static_cast<unsigned>(d.rd)
            << "] = ((x & 0xFF00FF00u) >> 8u) | ((x & 0x00FF00FFu) << 8u); }\n";
        break;

    case vitarecomp::ArmOpcodeKind::Uxtb:
        out << pad << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = " << read_reg(d, d.rm) << " & 0xFFu;\n";
        break;

    case vitarecomp::ArmOpcodeKind::Uxth:
        out << pad << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = " << read_reg(d, d.rm) << " & 0xFFFFu;\n";
        break;

    case vitarecomp::ArmOpcodeKind::Sxtb:
        out << pad << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = static_cast<std::uint32_t>(static_cast<std::int8_t>("
            << read_reg(d, d.rm) << " & 0xFFu));\n";
        break;

    case vitarecomp::ArmOpcodeKind::Sxth:
        out << pad << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = static_cast<std::uint32_t>(static_cast<std::int16_t>("
            << read_reg(d, d.rm) << " & 0xFFFFu));\n";
        break;

    case vitarecomp::ArmOpcodeKind::Ssat: {
        out << pad << "{ const std::int32_t val = static_cast<std::int32_t>(" << emit_shifted_rm(d) << "); ";
        if (d.imm >= 32u) {
            out << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = static_cast<std::uint32_t>(val); }\n";
        } else {
            const std::int32_t max_val = static_cast<std::int32_t>((1u << (d.imm - 1u)) - 1u);
            const std::int32_t min_val = -max_val - 1;
            out << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = static_cast<std::uint32_t>(std::clamp(val, "
                << min_val << ", " << max_val << ")); }\n";
        }
        break;
    }

    case vitarecomp::ArmOpcodeKind::Usat: {
        const std::uint32_t max_val = (d.imm >= 32u) ? 0xFFFFFFFFu : ((1u << d.imm) - 1u);
        out << pad << "{ const std::int32_t val = static_cast<std::int32_t>(" << emit_shifted_rm(d) << "); "
            << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = (val <= 0) ? 0u : std::min(static_cast<std::uint32_t>(val), "
            << max_val << "u); }\n";
        break;
    }

    case vitarecomp::ArmOpcodeKind::Ubfx:
    case vitarecomp::ArmOpcodeKind::Sbfx: {
        const std::uint32_t width = d.imm;
        const std::uint32_t mask = (width >= 32u) ? 0xFFFFFFFFu : ((1u << width) - 1u);
        if (d.kind == vitarecomp::ArmOpcodeKind::Ubfx) {
            out << pad << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = (" << read_reg(d, d.rm)
                << " >> " << static_cast<unsigned>(d.shift_amount) << "u) & " << mask << "u;\n";
        } else {
            out << pad << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = static_cast<std::uint32_t>(vitarecomp::sign_extend(("
                << read_reg(d, d.rm) << " >> " << static_cast<unsigned>(d.shift_amount) << "u) & " << mask << "u, " << width << "));\n";
        }
        break;
    }

    case vitarecomp::ArmOpcodeKind::Bfi:
    case vitarecomp::ArmOpcodeKind::Bfc: {
        const std::uint32_t lsb = d.shift_amount;
        const std::uint32_t msb = d.imm;
        const std::uint32_t width = (msb >= lsb) ? (msb - lsb + 1u) : 1u;
        const std::uint32_t raw_mask = (width >= 32u) ? 0xFFFFFFFFu : ((1u << width) - 1u);
        const std::uint32_t shifted_mask = raw_mask << lsb;
        if (d.kind == vitarecomp::ArmOpcodeKind::Bfc) {
            out << pad << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] &= ~" << shifted_mask << "u;\n";
        } else {
            out << pad << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = (ctx.gpr[" << static_cast<unsigned>(d.rd)
                << "] & ~" << shifted_mask << "u) | ((" << read_reg(d, d.rm) << " & " << raw_mask << "u) << " << lsb << "u);\n";
        }
        break;
    }

    case vitarecomp::ArmOpcodeKind::Ldr:
    case vitarecomp::ArmOpcodeKind::Ldrb:
    case vitarecomp::ArmOpcodeKind::Ldrh:
    case vitarecomp::ArmOpcodeKind::Ldrsb:
    case vitarecomp::ArmOpcodeKind::Ldrsh: {
        out << pad << "{ const std::uint32_t ea = " << emit_ea(d) << "; ";
        if (d.kind == vitarecomp::ArmOpcodeKind::Ldr) out << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = mem.load32(ea); ";
        else if (d.kind == vitarecomp::ArmOpcodeKind::Ldrb) out << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = mem.load8(ea); ";
        else if (d.kind == vitarecomp::ArmOpcodeKind::Ldrh) out << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = mem.load16(ea); ";
        else if (d.kind == vitarecomp::ArmOpcodeKind::Ldrsb)
            out << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = static_cast<std::uint32_t>(static_cast<std::int8_t>(mem.load8(ea))); ";
        else
            out << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = static_cast<std::uint32_t>(static_cast<std::int16_t>(mem.load16(ea))); ";
        out << "}\n";
        emit_post_writeback(out, d, pad);
        if (d.rd == 15u) {
            out << pad << "runtime.dispatch_call(ctx.gpr[15], ctx); return;\n";
        }
        break;
    }

    case vitarecomp::ArmOpcodeKind::Str:
    case vitarecomp::ArmOpcodeKind::Strb:
    case vitarecomp::ArmOpcodeKind::Strh: {
        out << pad << "{ const std::uint32_t ea = " << emit_ea(d) << "; ";
        if (d.kind == vitarecomp::ArmOpcodeKind::Str)
            out << "mem.store32(ea, " << read_reg(d, d.rd) << "); }\n";
        else if (d.kind == vitarecomp::ArmOpcodeKind::Strb)
            out << "mem.store8(ea, static_cast<std::uint8_t>(" << read_reg(d, d.rd) << ")); }\n";
        else
            out << "mem.store16(ea, static_cast<std::uint16_t>(" << read_reg(d, d.rd) << ")); }\n";
        emit_post_writeback(out, d, pad);
        break;
    }

    case vitarecomp::ArmOpcodeKind::Ldrd:
        out << pad << "{ const std::uint32_t ea = " << emit_ea(d) << "; ctx.gpr[" << static_cast<unsigned>(d.rd)
            << "] = mem.load32(ea); ctx.gpr[" << static_cast<unsigned>(d.rt2) << "] = mem.load32(ea + 4u); }\n";
        emit_post_writeback(out, d, pad);
        break;

    case vitarecomp::ArmOpcodeKind::Strd:
        out << pad << "{ const std::uint32_t ea = " << emit_ea(d) << "; mem.store32(ea, "
            << read_reg(d, d.rd) << "); mem.store32(ea + 4u, " << read_reg(d, d.rt2) << "); }\n";
        emit_post_writeback(out, d, pad);
        break;

    case vitarecomp::ArmOpcodeKind::Ldrex:
        out << pad << "{ const std::uint32_t ea = " << read_reg(d, d.rn) << " + " << d.imm
            << "u; ctx.exclusive_addr = ea; ctx.exclusive_valid = true; ctx.gpr["
            << static_cast<unsigned>(d.rd) << "] = mem.load32(ea); }\n";
        break;

    case vitarecomp::ArmOpcodeKind::Strex:
        out << pad << "{ const std::uint32_t ea = " << read_reg(d, d.rn) << " + " << d.imm
            << "u; if (ctx.exclusive_valid && ctx.exclusive_addr == ea) { mem.store32(ea, "
            << read_reg(d, d.rm) << "); ctx.gpr[" << static_cast<unsigned>(d.rd)
            << "] = 0u; } else { ctx.gpr[" << static_cast<unsigned>(d.rd)
            << "] = 1u; } ctx.exclusive_valid = false; }\n";
        break;

    case vitarecomp::ArmOpcodeKind::Ldm:
    case vitarecomp::ArmOpcodeKind::Stm: {
        const bool is_load = (d.kind == vitarecomp::ArmOpcodeKind::Ldm);
        int count = 0;
        for (int r = 0; r < 16; ++r) {
            if ((d.reg_list & (1u << r)) != 0u) ++count;
        }
        const std::uint32_t span = static_cast<std::uint32_t>(count) * 4u;
        out << pad << "{\n";
        out << pad << "    std::uint32_t addr = ctx.gpr[" << static_cast<unsigned>(d.rn) << "]";
        if (!d.add_offset) {
            out << " - " << span << "u" << (d.pre_index ? "" : " + 4u");
        } else if (d.pre_index) {
            out << " + 4u";
        }
        out << ";\n";
        for (int r = 0; r < 16; ++r) {
            if ((d.reg_list & (1u << r)) == 0u) continue;
            if (is_load) {
                out << pad << "    ctx.gpr[" << r << "] = mem.load32(addr); addr += 4u;\n";
            } else {
                out << pad << "    mem.store32(addr, " << read_reg(d, static_cast<std::uint8_t>(r)) << "); addr += 4u;\n";
            }
        }
        if (d.writeback) {
            out << pad << "    ctx.gpr[" << static_cast<unsigned>(d.rn) << "] "
                << (d.add_offset ? "+= " : "-= ") << span << "u;\n";
        }
        if (is_load && (d.reg_list & (1u << 15u)) != 0u) {
            out << pad << "    ctx.branch_exchange(ctx.gpr[15]); return;\n";
        }
        out << pad << "}\n";
        break;
    }

    case vitarecomp::ArmOpcodeKind::B:
        if (fn.block_starts.contains(d.target_address)) {
            out << pad << "goto L_" << vitarecomp::hex32(d.target_address).substr(2) << ";\n";
        } else {
            const std::uint32_t encoded = (d.target_mode == vitarecomp::IsaMode::Thumb)
                                              ? (d.target_address | 1u)
                                              : (d.target_address & ~3u);
            out << pad << "runtime.dispatch_call(" << vitarecomp::hex32(encoded) << "u, ctx); return;\n";
        }
        break;

    case vitarecomp::ArmOpcodeKind::Bl:
    case vitarecomp::ArmOpcodeKind::BlxImm: {
        const std::uint32_t ret_lr = (d.address + d.byte_length) | (d.mode == vitarecomp::IsaMode::Thumb ? 1u : 0u);
        out << pad << "ctx.set_lr(" << vitarecomp::hex32(ret_lr) << "u);\n";
        const auto imp_it = import_slots.find(d.target_address & ~1u);
        if (imp_it != import_slots.end()) {
            out << pad << "runtime.invoke_import_cached(" << imp_it->second.first << "u, \""
                << imp_it->second.second.library << "\", " << vitarecomp::hex32(imp_it->second.second.nid) << "u, ctx);\n"
                << pad << "if (runtime.stopped()) return;\n";
        } else {
            const std::uint32_t encoded = (d.target_mode == vitarecomp::IsaMode::Thumb)
                                              ? (d.target_address | 1u)
                                              : (d.target_address & ~3u);
            out << pad << "runtime.dispatch_call(" << vitarecomp::hex32(encoded) << "u, ctx);\n"
                << pad << "if (runtime.stopped()) return;\n";
        }
        break;
    }

    case vitarecomp::ArmOpcodeKind::Bx:
        if (d.is_return) {
            out << pad << "ctx.branch_exchange(ctx.lr()); return;\n";
        } else {
            out << pad << "runtime.dispatch_call(ctx.gpr[" << static_cast<unsigned>(d.rm) << "], ctx); return;\n";
        }
        break;

    case vitarecomp::ArmOpcodeKind::BlxReg: {
        const std::uint32_t ret_lr = (d.address + d.byte_length) | (d.mode == vitarecomp::IsaMode::Thumb ? 1u : 0u);
        out << pad << "{ const std::uint32_t target = ctx.gpr[" << static_cast<unsigned>(d.rm) << "]; "
            << "ctx.set_lr(" << vitarecomp::hex32(ret_lr) << "u); "
            << "runtime.dispatch_call(target, ctx); }\n"
            << pad << "if (runtime.stopped()) return;\n";
        break;
    }

    case vitarecomp::ArmOpcodeKind::Cbz:
    case vitarecomp::ArmOpcodeKind::Cbnz: {
        const char *cmp_op = (d.kind == vitarecomp::ArmOpcodeKind::Cbz) ? " == 0u" : " != 0u";
        out << pad << "if (ctx.gpr[" << static_cast<unsigned>(d.rn) << "]" << cmp_op << ") ";
        if (fn.block_starts.contains(d.target_address)) {
            out << "goto L_" << vitarecomp::hex32(d.target_address).substr(2) << ";\n";
        } else {
            out << "{ runtime.dispatch_call(" << vitarecomp::hex32(d.target_address | 1u) << "u, ctx); return; }\n";
        }
        break;
    }

    case vitarecomp::ArmOpcodeKind::Tbb:
    case vitarecomp::ArmOpcodeKind::Tbh: {
        const auto jt = fn.jump_tables.find(d.address);
        if (jt != fn.jump_tables.end() && !jt->second.empty()) {
            out << pad << "switch (ctx.gpr[" << static_cast<unsigned>(d.rm) << "]) {\n";
            for (std::size_t idx = 0; idx < jt->second.size(); ++idx) {
                const std::uint32_t tgt = jt->second[idx];
                if (fn.block_starts.contains(tgt)) {
                    out << pad << "case " << idx << "u: goto L_" << vitarecomp::hex32(tgt).substr(2) << ";\n";
                } else {
                    out << pad << "case " << idx << "u: runtime.dispatch_call(" << vitarecomp::hex32(tgt | 1u)
                        << "u, ctx); return;\n";
                }
            }
            out << pad << "default: break;\n" << pad << "}\n";
        }
        const std::string base = (d.rn == 15u) ? (std::to_string(d.address + 4u) + "u") : read_reg(d, d.rn);
        if (d.kind == vitarecomp::ArmOpcodeKind::Tbb) {
            out << pad << "runtime.dispatch_call(((" << (d.address + 4u) << "u + static_cast<std::uint32_t>(mem.load8("
                << base << " + ctx.gpr[" << static_cast<unsigned>(d.rm) << "])) * 2u) | 1u), ctx); return;\n";
        } else {
            out << pad << "runtime.dispatch_call(((" << (d.address + 4u) << "u + static_cast<std::uint32_t>(mem.load16("
                << base << " + (ctx.gpr[" << static_cast<unsigned>(d.rm) << "] << 1u))) * 2u) | 1u), ctx); return;\n";
        }
        break;
    }

    case vitarecomp::ArmOpcodeKind::Mrc:
        if (d.coproc == 15u && d.crn == 13u && d.crm == 0u && d.opc2 == 2u) {
            out << pad << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = ctx.tpidrurw;\n";
        } else {
            out << pad << "runtime.unsupported(" << vitarecomp::hex32(d.address) << "u, "
                << vitarecomp::hex32(d.raw) << "u, \"MRC\");\n";
        }
        break;

    case vitarecomp::ArmOpcodeKind::Mrs:
        out << pad << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = ctx.cpsr();\n";
        break;

    case vitarecomp::ArmOpcodeKind::Vldr:
    case vitarecomp::ArmOpcodeKind::Vstr: {
        const std::string ea = read_reg(d, d.rn) + (d.add_offset ? " + " : " - ") + std::to_string(d.imm) + "u";
        if (d.kind == vitarecomp::ArmOpcodeKind::Vldr) {
            if (d.is_double) {
                out << pad << "ctx.vfp.d[" << static_cast<unsigned>(d.rd) << "] = mem.load64(" << ea << ");\n";
            } else {
                out << pad << "ctx.vfp.u32[" << static_cast<unsigned>(d.rd) << "] = mem.load32(" << ea << ");\n";
            }
        } else {
            if (d.is_double) {
                out << pad << "mem.store64(" << ea << ", ctx.vfp.d[" << static_cast<unsigned>(d.rd) << "]);\n";
            } else {
                out << pad << "mem.store32(" << ea << ", ctx.vfp.u32[" << static_cast<unsigned>(d.rd) << "]);\n";
            }
        }
        break;
    }

    case vitarecomp::ArmOpcodeKind::Vldm:
    case vitarecomp::ArmOpcodeKind::Vstm: {
        const bool is_load = (d.kind == vitarecomp::ArmOpcodeKind::Vldm);
        const std::uint32_t words = d.imm;
        const std::uint32_t bytes = words * 4u;
        const std::uint32_t base_s = d.is_double ? static_cast<std::uint32_t>(d.rd) * 2u : static_cast<std::uint32_t>(d.rd);
        out << pad << "{\n";
        out << pad << "    std::uint32_t addr = ctx.gpr[" << static_cast<unsigned>(d.rn) << "]";
        if (!d.add_offset) out << " - " << bytes << "u";
        out << ";\n";
        out << pad << "    for (std::uint32_t i = 0u; i < " << words << "u; ++i) {\n";
        if (is_load) {
            out << pad << "        ctx.vfp.u32[(" << base_s << "u + i) & 63u] = mem.load32(addr + i * 4u);\n";
        } else {
            out << pad << "        mem.store32(addr + i * 4u, ctx.vfp.u32[(" << base_s << "u + i) & 63u]);\n";
        }
        out << pad << "    }\n";
        if (d.writeback) {
            out << pad << "    ctx.gpr[" << static_cast<unsigned>(d.rn) << "] " << (d.add_offset ? "+= " : "-= ")
                << bytes << "u;\n";
        }
        out << pad << "}\n";
        break;
    }

    case vitarecomp::ArmOpcodeKind::VmovCore:
        if (d.vfp_scalar_lane && d.rt2 != 0u) {
            // 64-bit transfer Dm <-> (Rt, Rt2)
            if (d.vfp_to_arm) {
                out << pad << "{ const std::uint64_t dv = ctx.vfp.d[" << static_cast<unsigned>(d.rd)
                    << "]; ctx.gpr[" << static_cast<unsigned>(d.rm) << "] = static_cast<std::uint32_t>(dv); ctx.gpr["
                    << static_cast<unsigned>(d.rt2) << "] = static_cast<std::uint32_t>(dv >> 32u); }\n";
            } else {
                out << pad << "ctx.vfp.d[" << static_cast<unsigned>(d.rd) << "] = static_cast<std::uint64_t>(ctx.gpr["
                    << static_cast<unsigned>(d.rm) << "]) | (static_cast<std::uint64_t>(ctx.gpr["
                    << static_cast<unsigned>(d.rt2) << "]) << 32u);\n";
            }
        } else if (d.vfp_scalar_lane) {
            const std::uint32_t slot = static_cast<std::uint32_t>(d.rn) * 2u + d.vfp_lane;
            if (d.vfp_to_arm) {
                out << pad << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = ctx.vfp.u32[" << slot << "];\n";
            } else {
                out << pad << "ctx.vfp.u32[" << slot << "] = ctx.gpr[" << static_cast<unsigned>(d.rd) << "];\n";
            }
        } else {
            if (d.vfp_to_arm) {
                out << pad << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = ctx.vfp.u32[" << static_cast<unsigned>(d.rn) << "];\n";
            } else {
                out << pad << "ctx.vfp.u32[" << static_cast<unsigned>(d.rn) << "] = ctx.gpr[" << static_cast<unsigned>(d.rd) << "];\n";
            }
        }
        break;

    case vitarecomp::ArmOpcodeKind::Vmov:
        if (d.uses_imm) {
            if (d.is_double) {
                out << pad << "ctx.vfp.dp[" << static_cast<unsigned>(d.rd) << "] = vitarecomp::vfp_expand_imm64(" << d.imm << "u);\n";
            } else {
                out << pad << "ctx.vfp.s[" << static_cast<unsigned>(d.rd) << "] = vitarecomp::vfp_expand_imm32(" << d.imm << "u);\n";
            }
        } else {
            if (d.is_double) {
                out << pad << "ctx.vfp.d[" << static_cast<unsigned>(d.rd) << "] = ctx.vfp.d[" << static_cast<unsigned>(d.rm) << "];\n";
            } else {
                out << pad << "ctx.vfp.u32[" << static_cast<unsigned>(d.rd) << "] = ctx.vfp.u32[" << static_cast<unsigned>(d.rm) << "];\n";
            }
        }
        break;

    case vitarecomp::ArmOpcodeKind::Vadd:
    case vitarecomp::ArmOpcodeKind::Vsub:
    case vitarecomp::ArmOpcodeKind::Vmul:
    case vitarecomp::ArmOpcodeKind::Vdiv: {
        const char *op = d.kind == vitarecomp::ArmOpcodeKind::Vadd ? " + "
                         : d.kind == vitarecomp::ArmOpcodeKind::Vsub ? " - "
                         : d.kind == vitarecomp::ArmOpcodeKind::Vmul ? " * " : " / ";
        const char *arr = d.is_double ? "ctx.vfp.dp[" : "ctx.vfp.s[";
        out << pad << arr << static_cast<unsigned>(d.rd) << "] = " << arr << static_cast<unsigned>(d.rn) << "]"
            << op << arr << static_cast<unsigned>(d.rm) << "];\n";
        break;
    }

    case vitarecomp::ArmOpcodeKind::Vmla:
    case vitarecomp::ArmOpcodeKind::Vmls:
    case vitarecomp::ArmOpcodeKind::Vnmla:
    case vitarecomp::ArmOpcodeKind::Vnmls:
    case vitarecomp::ArmOpcodeKind::Vnmul: {
        const char *arr = d.is_double ? "ctx.vfp.dp[" : "ctx.vfp.s[";
        const std::string rd_s = std::string(arr) + std::to_string(d.rd) + "]";
        const std::string rn_s = std::string(arr) + std::to_string(d.rn) + "]";
        const std::string rm_s = std::string(arr) + std::to_string(d.rm) + "]";
        if (d.kind == vitarecomp::ArmOpcodeKind::Vmla) out << pad << rd_s << " += (" << rn_s << " * " << rm_s << ");\n";
        else if (d.kind == vitarecomp::ArmOpcodeKind::Vmls) out << pad << rd_s << " -= (" << rn_s << " * " << rm_s << ");\n";
        else if (d.kind == vitarecomp::ArmOpcodeKind::Vnmla) out << pad << rd_s << " = -" << rd_s << " - (" << rn_s << " * " << rm_s << ");\n";
        else if (d.kind == vitarecomp::ArmOpcodeKind::Vnmls) out << pad << rd_s << " = -" << rd_s << " + (" << rn_s << " * " << rm_s << ");\n";
        else out << pad << rd_s << " = -(" << rn_s << " * " << rm_s << ");\n";
        break;
    }

    case vitarecomp::ArmOpcodeKind::Vabs:
    case vitarecomp::ArmOpcodeKind::Vneg:
    case vitarecomp::ArmOpcodeKind::Vsqrt: {
        const char *arr = d.is_double ? "ctx.vfp.dp[" : "ctx.vfp.s[";
        const std::string rd_s = std::string(arr) + std::to_string(d.rd) + "]";
        const std::string rm_s = std::string(arr) + std::to_string(d.rm) + "]";
        if (d.kind == vitarecomp::ArmOpcodeKind::Vabs) out << pad << rd_s << " = std::abs(" << rm_s << ");\n";
        else if (d.kind == vitarecomp::ArmOpcodeKind::Vneg) out << pad << rd_s << " = -" << rm_s << ";\n";
        else out << pad << rd_s << " = std::sqrt(" << rm_s << ");\n";
        break;
    }

    case vitarecomp::ArmOpcodeKind::Vcmp:
        if (d.is_double) {
            out << pad << "vitarecomp::vfp_cmp_f64(ctx, ctx.vfp.dp[" << static_cast<unsigned>(d.rd) << "], "
                << (d.vfp_cmp_zero ? "0.0" : ("ctx.vfp.dp[" + std::to_string(d.rm) + "]")) << ");\n";
        } else {
            out << pad << "vitarecomp::vfp_cmp_f32(ctx, ctx.vfp.s[" << static_cast<unsigned>(d.rd) << "], "
                << (d.vfp_cmp_zero ? "0.0f" : ("ctx.vfp.s[" + std::to_string(d.rm) + "]")) << ");\n";
        }
        break;

    case vitarecomp::ArmOpcodeKind::Vmrs:
        if (d.rd == 15u) {
            out << pad << "ctx.n = (ctx.fpscr >> 31u) & 1u; ctx.z = (ctx.fpscr >> 30u) & 1u; "
                << "ctx.c = (ctx.fpscr >> 29u) & 1u; ctx.v = (ctx.fpscr >> 28u) & 1u;\n";
        } else {
            out << pad << "ctx.gpr[" << static_cast<unsigned>(d.rd) << "] = ctx.fpscr;\n";
        }
        break;

    case vitarecomp::ArmOpcodeKind::Vcvt:
        out << pad << "vitarecomp::vfp_exec_cvt(ctx, " << (d.is_double ? "true" : "false") << ", "
            << static_cast<unsigned>(d.vfp_cvt_op) << "u, " << (d.uses_imm ? "true" : "false") << ", "
            << (d.vfp_to_arm ? "true" : "false") << ", " << static_cast<unsigned>(d.rd) << "u, "
            << static_cast<unsigned>(d.rm) << "u);\n";
        break;

    case vitarecomp::ArmOpcodeKind::Neon:
        out << pad << "vitarecomp::exec_neon(ctx, mem, " << vitarecomp::hex32(d.raw) << "u);\n";
        break;

    default:
        out << pad << "runtime.unsupported(" << vitarecomp::hex32(d.address) << "u, "
            << vitarecomp::hex32(d.raw) << "u, \"" << vitarecomp::opcode_name(d.kind) << "\"); return;\n";
        break;
    }

    if (conditional) {
        out << "    }\n";
    }
    if (in_it_block) {
        it_advance_state(it_state);
    }
}

} // namespace

int main(int argc, char **argv) {
    try {
        if (argc < 3) {
            std::cerr << "Usage: vita_recomp <decrypted ELF/FSELF> <output_dir> [--max-insns-per-unit N] [--load-base HEX]\n";
            return 2;
        }
        const std::filesystem::path input = argv[1];
        const std::filesystem::path out_dir = argv[2];
        std::size_t max_insns_per_unit = 4000u;
        std::uint32_t load_base = vitarecomp::kDefaultVitaLoadBase;

        for (int i = 3; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--max-insns-per-unit" && i + 1 < argc) {
                max_insns_per_unit = static_cast<std::size_t>(std::stoul(argv[++i]));
            } else if (arg == "--load-base" && i + 1 < argc) {
                load_base = static_cast<std::uint32_t>(std::stoul(argv[++i], nullptr, 0));
            }
        }

        const auto elf = vitarecomp::VitaElfImage::from_file(input);
        vitarecomp::GuestMemory memory;
        elf.load_into(memory, load_base);
        (void)elf.apply_relocations(memory, load_base);
        const auto program = vitarecomp::analyze_program(elf, memory, load_base);

        std::unordered_map<std::uint32_t, std::pair<std::uint32_t, vitarecomp::VitaImport>> import_slots;
        std::uint32_t next_slot = 0u;
        for (const auto &[stub_addr, imp] : program.import_stubs) {
            import_slots.emplace(stub_addr, std::make_pair(next_slot++, imp));
        }

        std::filesystem::create_directories(out_dir);
        std::vector<std::string> unit_files;
        struct RegEntry {
            std::uint32_t entry{};
            std::string cpp_name;
        };
        std::vector<RegEntry> reg_entries;

        std::size_t unit_idx = 0u;
        std::size_t cur_insns = 0u;
        std::ostringstream unit_stream;

        auto flush_unit = [&]() {
            if (cur_insns == 0u && unit_stream.str().empty()) return;
            std::ostringstream fname;
            fname << "unit_" << std::setw(4) << std::setfill('0') << unit_idx << ".cpp";
            const std::filesystem::path unit_path = out_dir / fname.str();
            std::ofstream out(unit_path);
            out << "#include \"vitarecomp/runtime.hpp\"\n"
                << "#include \"vitarecomp/common.hpp\"\n"
                << "#include \"vitarecomp/vfp_neon.hpp\"\n\n"
                << "#include <bit>\n#include <cmath>\n#include <climits>\n\n"
                << "namespace vitarecomp::generated {\n\n"
                << unit_stream.str()
                << "} // namespace vitarecomp::generated\n";
            unit_files.push_back(fname.str());
            unit_stream.str("");
            unit_stream.clear();
            cur_insns = 0u;
            ++unit_idx;
        };

        for (const auto &fn : program.functions) {
            const std::string cpp_name = safe_ident(fn.name, fn.entry);
            reg_entries.push_back({fn.entry, cpp_name});

            unit_stream << "void " << cpp_name << "(vitarecomp::Runtime &runtime, vitarecomp::ArmContext &ctx) {\n"
                        << "    auto mem = runtime.memory().aot_fast_view();\n";
            std::uint8_t it_state = 0u;
            std::uint32_t expected_next_addr = fn.entry & ~1u;
            for (const auto &insn : fn.instructions) {
                if (insn.address != expected_next_addr) {
                    it_state = 0u;
                }
                emit_instruction(unit_stream, fn, insn, import_slots, it_state);
                expected_next_addr = insn.address + insn.byte_length;
            }
            unit_stream << "}\n\n";
            cur_insns += fn.instructions.size();
            if (cur_insns >= max_insns_per_unit) {
                flush_unit();
            }
        }
        flush_unit();

        {
            std::ofstream out(out_dir / "recomp_register.cpp");
            out << "#include \"vitarecomp/runtime.hpp\"\n\n"
                << "namespace vitarecomp::generated {\n";
            for (const auto &r : reg_entries) {
                out << "void " << r.cpp_name << "(vitarecomp::Runtime &, vitarecomp::ArmContext &);\n";
            }
            out << "} // namespace vitarecomp::generated\n\n"
                << "void vitarecomp_register_all(vitarecomp::Runtime &rt) {\n";
            for (const auto &r : reg_entries) {
                out << "    rt.register_function(" << vitarecomp::hex32(r.entry) << "u, &vitarecomp::generated::"
                    << r.cpp_name << ", \"" << r.cpp_name << "\");\n";
            }
            out << "}\n";
        }

        {
            std::ofstream out(out_dir / "recomp_manifest.cmake");
            out << "set(VITARECOMP_GENERATED_SOURCES\n"
                << "    \"${CMAKE_CURRENT_LIST_DIR}/recomp_register.cpp\"\n";
            for (const auto &uf : unit_files) {
                out << "    \"${CMAKE_CURRENT_LIST_DIR}/" << uf << "\"\n";
            }
            out << ")\n";
        }

        std::cout << "Lifted " << program.functions.size() << " functions into " << unit_files.size()
                  << " translation unit(s) in " << out_dir.string() << "\n";
        return 0;
    } catch (const std::exception &ex) {
        std::cerr << "Error: " << ex.what() << "\n";
        return 1;
    }
}
