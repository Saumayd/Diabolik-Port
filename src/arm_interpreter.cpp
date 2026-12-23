#include "vitarecomp/arm_interpreter.hpp"
#include "vitarecomp/arm_decoder.hpp"
#include "vitarecomp/common.hpp"
#include "vitarecomp/guest_execution.hpp"
#include "vitarecomp/vfp_neon.hpp"

#include <algorithm>
#include <bit>
#include <climits>
#include <cmath>
#include <string>

namespace vitarecomp {

namespace {

constexpr std::uint32_t kGuestReturnSentinel = 0xFFFFFFFEu;

[[nodiscard]] std::uint32_t pc_read_value(const DecodedArmInsn &d) noexcept {
    if (d.mode == IsaMode::Arm) return d.address + 8u;
    return (d.address + 4u) & ~3u;
}

[[nodiscard]] std::uint32_t read_reg(const DecodedArmInsn &d, const ArmContext &ctx, std::uint8_t r) noexcept {
    if (r == 15u) return pc_read_value(d);
    return ctx.gpr[r];
}

[[nodiscard]] std::uint32_t eval_shifted_rm(const DecodedArmInsn &d, const ArmContext &ctx) noexcept {
    const std::uint32_t rm = read_reg(d, ctx, d.rm);
    if (d.uses_reg_shift) {
        const std::uint32_t rs = read_reg(d, ctx, d.rs) & 0xFFu;
        switch (d.shift_type) {
        case ShiftType::Lsl:
            return (rs >= 32u) ? 0u : (rm << rs);
        case ShiftType::Lsr:
            return (rs >= 32u) ? 0u : (rm >> rs);
        case ShiftType::Asr:
            return static_cast<std::uint32_t>(static_cast<std::int32_t>(rm) >> (rs >= 32u ? 31u : rs));
        case ShiftType::Ror:
            return ror32(rm, rs);
        default:
            return rm;
        }
    }
    if (d.shift_amount == 0u && d.shift_type == ShiftType::Lsl) return rm;
    const std::uint32_t amt = d.shift_amount;
    switch (d.shift_type) {
    case ShiftType::Lsl:
        return amt >= 32u ? 0u : (rm << amt);
    case ShiftType::Lsr:
        return amt >= 32u ? 0u : (rm >> amt);
    case ShiftType::Asr:
        return amt >= 32u
                   ? static_cast<std::uint32_t>(static_cast<std::int32_t>(rm) >> 31)
                   : static_cast<std::uint32_t>(static_cast<std::int32_t>(rm) >> amt);
    case ShiftType::Ror:
        return ror32(rm, amt);
    case ShiftType::Rrx:
        return (static_cast<std::uint32_t>(ctx.c ? 1u : 0u) << 31u) | (rm >> 1u);
    }
    return rm;
}

[[nodiscard]] std::uint32_t eval_operand2(const DecodedArmInsn &d, const ArmContext &ctx) noexcept {
    if (d.uses_imm) return d.imm;
    return eval_shifted_rm(d, ctx);
}

[[nodiscard]] std::uint32_t eval_ea(const DecodedArmInsn &d, const ArmContext &ctx) noexcept {
    const std::uint32_t base = read_reg(d, ctx, d.rn);
    const std::uint32_t off = d.uses_imm ? d.imm : eval_shifted_rm(d, ctx);
    if (!d.pre_index) return base;
    return d.add_offset ? (base + off) : (base - off);
}

void apply_post_writeback(const DecodedArmInsn &d, ArmContext &ctx) noexcept {
    if ((!d.pre_index || d.writeback) && d.rn != 15u) {
        const std::uint32_t off = d.uses_imm ? d.imm : eval_shifted_rm(d, ctx);
        ctx.gpr[d.rn] = d.add_offset ? (ctx.gpr[d.rn] + off) : (ctx.gpr[d.rn] - off);
    }
}

void advance_it_state(std::uint8_t &it_state) noexcept {
    if ((it_state & 0x07u) == 0u) {
        it_state = 0u;
    } else {
        const std::uint8_t low5 = static_cast<std::uint8_t>((it_state << 1u) & 0x1Fu);
        it_state = static_cast<std::uint8_t>((it_state & 0xE0u) | low5);
    }
}

[[nodiscard]] std::uint32_t encode_target(std::uint32_t addr, IsaMode mode) noexcept {
    return (mode == IsaMode::Thumb) ? (addr | 1u) : (addr & ~3u);
}

} // namespace

void ArmInterpreter::register_import_stub(const VitaImport &import_entry) {
    if (import_entry.stub_address != 0u) {
        import_stubs_[import_entry.stub_address & ~1u] = import_entry;
    }
}

void ArmInterpreter::register_import_stubs(const VitaElfImage &elf, const GuestMemory &memory,
                                           std::uint32_t load_base) {
    if (const auto mod = elf.find_module_info(memory, load_base)) {
        for (const auto &imp : elf.scan_imports(memory, *mod, load_base)) {
            register_import_stub(imp);
        }
    }
}

bool ArmInterpreter::has_import_stub(std::uint32_t address) const noexcept {
    return import_stubs_.contains(address & ~1u);
}

bool ArmInterpreter::can_execute(const GuestMemory &memory, std::uint32_t encoded_pc) const noexcept {
    const std::uint32_t aligned = encoded_pc & ~1u;
    if (aligned < GuestMemory::kPageSize || aligned == kGuestReturnSentinel) {
        return false;
    }
    if (has_import_stub(aligned)) {
        return true;
    }
    const std::size_t min_size = (encoded_pc & 1u) != 0u ? 2u : 4u;
    return memory.is_mapped(aligned, min_size);
}

InterpretResult ArmInterpreter::run(Runtime &runtime, ArmContext &ctx, std::uint32_t entry_encoded_pc,
                                    const InterpretOptions &options) const {
    InterpretResult result{};
    const std::uint32_t stop_lr = options.use_existing_lr ? ctx.lr() : kGuestReturnSentinel;
    if (!options.use_existing_lr) {
        ctx.set_lr(kGuestReturnSentinel);
    }
    ctx.it_state = 0u;
    ctx.branch_exchange(entry_encoded_pc);

    GuestMemory &mem = runtime.memory();
    auto fast_mem = mem.aot_fast_view();
    std::uint32_t prev_pc = 0u;
    std::uint32_t prev_raw = 0u;

    while (!runtime.stopped()) {
        if ((ctx.pc() & ~1u) == kGuestReturnSentinel ||
            (options.use_existing_lr && result.steps > 0u && (ctx.pc() & ~1u) == (stop_lr & ~1u))) {
            result.returned_to_sentinel = true;
            return result;
        }
        if (options.max_steps != 0u && result.steps >= options.max_steps) {
            runtime.stop("Interpreter reached max steps (" + std::to_string(options.max_steps) + ")");
            return result;
        }
        if ((result.steps & 0x0FFFu) == 0u && result.steps > 0u && guest_timeslice) {
            guest_timeslice();
            if (runtime.stopped()) return result;
        }

        const std::uint32_t aligned_pc = ctx.thumb ? (ctx.pc() & ~1u) : (ctx.pc() & ~3u);
        if (const auto stub_it = import_stubs_.find(aligned_pc); stub_it != import_stubs_.end()) {
            runtime.invoke_import(stub_it->second.library, stub_it->second.nid, ctx);
            if (runtime.stopped()) return result;
            ctx.branch_exchange(ctx.lr());
            ++result.steps;
            continue;
        }

        if (options.dispatch_registered_functions &&
            !(options.skip_registered_at_entry && result.steps == 0u) &&
            runtime.has_function(ctx.encoded_pc())) {
            runtime.dispatch_call(ctx.encoded_pc(), ctx);
            ++result.steps;
            continue;
        }

        const std::size_t min_fetch = ctx.thumb ? 2u : 4u;
        if (aligned_pc < GuestMemory::kPageSize || !mem.is_mapped(aligned_pc, min_fetch)) {
            runtime.stop("Unmapped instruction fetch at " + hex32(aligned_pc) +
                         " (prev_pc=" + hex32(prev_pc) + ", prev_raw=" + hex32(prev_raw) + ")");
            return result;
        }

        DecodedArmInsn d;
        if (ctx.thumb) {
            const std::uint16_t hw1 = mem.read16(aligned_pc);
            std::uint16_t hw2 = 0u;
            if (is_thumb32_prefix(hw1)) {
                if (!mem.is_mapped(aligned_pc + 2u, 2u)) {
                    runtime.stop("Truncated Thumb-2 instruction fetch at " + hex32(aligned_pc));
                    return result;
                }
                hw2 = mem.read16(aligned_pc + 2u);
            }
            d = decode_thumb(aligned_pc, hw1, hw2);
        } else {
            d = decode_arm32(aligned_pc, mem.read32(aligned_pc));
        }

        const bool in_it_block = (ctx.it_state != 0u);
        const std::uint8_t cond = in_it_block
                                      ? static_cast<std::uint8_t>((ctx.it_state >> 4u) & 0xFu)
                                      : static_cast<std::uint8_t>(d.cond);
        const bool passed = (cond == 14u || cond == 15u) ? true : ctx.condition_passed(cond);
        const bool update_flags = d.set_flags && !in_it_block;
        bool branched = false;

        if (passed) {
            const std::uint32_t op2 = eval_operand2(d, ctx);
            switch (d.kind) {
            case ArmOpcodeKind::Nop:
            case ArmOpcodeKind::Dmb:
            case ArmOpcodeKind::Dsb:
            case ArmOpcodeKind::Isb:
                break;

            case ArmOpcodeKind::It:
                ctx.it_state = static_cast<std::uint8_t>(((d.it_firstcond & 0xFu) << 4u) | (d.it_mask & 0x0Fu));
                break;

            case ArmOpcodeKind::Svc:
                runtime.svc(d.address, d.imm, ctx);
                break;

            case ArmOpcodeKind::Mov: {
                const std::uint32_t v = op2;
                ctx.gpr[d.rd] = v;
                if (update_flags) ctx.set_nz(v);
                if (d.is_return) {
                    ctx.branch_exchange(ctx.lr());
                    branched = true;
                } else if (d.rd == 15u || d.is_indirect_branch) {
                    if (d.mode == IsaMode::Arm) ctx.branch_exchange(v);
                    else ctx.set_pc(v & ~1u);
                    branched = true;
                }
                break;
            }

            case ArmOpcodeKind::Mvn: {
                const std::uint32_t v = ~op2;
                ctx.gpr[d.rd] = v;
                if (update_flags) ctx.set_nz(v);
                break;
            }

            case ArmOpcodeKind::Movw:
                ctx.gpr[d.rd] = d.imm;
                break;

            case ArmOpcodeKind::Movt:
                ctx.gpr[d.rd] = (ctx.gpr[d.rd] & 0x0000FFFFu) | (d.imm << 16u);
                break;

            case ArmOpcodeKind::Add:
            case ArmOpcodeKind::Adc: {
                const std::uint32_t a = read_reg(d, ctx, d.rn);
                const std::uint32_t b = op2;
                const std::uint64_t cin = (d.kind == ArmOpcodeKind::Adc && ctx.c) ? 1ull : 0ull;
                const std::uint64_t s = static_cast<std::uint64_t>(a) + b + cin;
                const std::uint32_t r = static_cast<std::uint32_t>(s);
                ctx.gpr[d.rd] = r;
                if (update_flags) {
                    ctx.set_nz(r);
                    ctx.c = (s >> 32u) != 0ull;
                    ctx.v = (((a ^ b) & 0x80000000u) == 0u) && (((a ^ r) & 0x80000000u) != 0u);
                }
                if (d.rd == 15u) {
                    ctx.set_pc(ctx.thumb ? (r & ~1u) : (r & ~3u));
                    branched = true;
                }
                break;
            }

            case ArmOpcodeKind::Sub:
            case ArmOpcodeKind::Sbc: {
                const std::uint32_t a = read_reg(d, ctx, d.rn);
                const std::uint32_t b = op2;
                const std::uint64_t bin = (d.kind == ArmOpcodeKind::Sbc && !ctx.c) ? 1ull : 0ull;
                const std::uint64_t rhs = static_cast<std::uint64_t>(b) + bin;
                const std::uint32_t r = static_cast<std::uint32_t>(static_cast<std::uint64_t>(a) - rhs);
                ctx.gpr[d.rd] = r;
                if (update_flags) {
                    ctx.set_nz(r);
                    ctx.c = (static_cast<std::uint64_t>(a) >= rhs);
                    ctx.v = (((a ^ b) & 0x80000000u) != 0u) && (((a ^ r) & 0x80000000u) != 0u);
                }
                if (d.rd == 15u) {
                    ctx.set_pc(ctx.thumb ? (r & ~1u) : (r & ~3u));
                    branched = true;
                }
                break;
            }

            case ArmOpcodeKind::Rsb:
            case ArmOpcodeKind::Rsc: {
                const std::uint32_t a = op2;
                const std::uint32_t b = read_reg(d, ctx, d.rn);
                const std::uint64_t bin = (d.kind == ArmOpcodeKind::Rsc && !ctx.c) ? 1ull : 0ull;
                const std::uint64_t rhs = static_cast<std::uint64_t>(b) + bin;
                const std::uint32_t r = static_cast<std::uint32_t>(static_cast<std::uint64_t>(a) - rhs);
                ctx.gpr[d.rd] = r;
                if (update_flags) {
                    ctx.set_nz(r);
                    ctx.c = (static_cast<std::uint64_t>(a) >= rhs);
                    ctx.v = (((a ^ b) & 0x80000000u) != 0u) && (((a ^ r) & 0x80000000u) != 0u);
                }
                break;
            }

            case ArmOpcodeKind::Cmp: {
                const std::uint32_t a = read_reg(d, ctx, d.rn);
                const std::uint32_t b = op2;
                const std::uint32_t r = a - b;
                ctx.set_nz(r);
                ctx.c = (a >= b);
                ctx.v = (((a ^ b) & 0x80000000u) != 0u) && (((a ^ r) & 0x80000000u) != 0u);
                break;
            }

            case ArmOpcodeKind::Cmn: {
                const std::uint32_t a = read_reg(d, ctx, d.rn);
                const std::uint32_t b = op2;
                const std::uint64_t s = static_cast<std::uint64_t>(a) + b;
                const std::uint32_t r = static_cast<std::uint32_t>(s);
                ctx.set_nz(r);
                ctx.c = (s >> 32u) != 0ull;
                ctx.v = (((a ^ b) & 0x80000000u) == 0u) && (((a ^ r) & 0x80000000u) != 0u);
                break;
            }

            case ArmOpcodeKind::And:
            case ArmOpcodeKind::Orr:
            case ArmOpcodeKind::Orn:
            case ArmOpcodeKind::Eor:
            case ArmOpcodeKind::Bic: {
                const std::uint32_t a = read_reg(d, ctx, d.rn);
                std::uint32_t r = 0u;
                if (d.kind == ArmOpcodeKind::And) r = a & op2;
                else if (d.kind == ArmOpcodeKind::Orr) r = a | op2;
                else if (d.kind == ArmOpcodeKind::Orn) r = a | ~op2;
                else if (d.kind == ArmOpcodeKind::Eor) r = a ^ op2;
                else r = a & ~op2;
                ctx.gpr[d.rd] = r;
                if (update_flags) ctx.set_nz(r);
                break;
            }

            case ArmOpcodeKind::Tst:
                ctx.set_nz(read_reg(d, ctx, d.rn) & op2);
                break;

            case ArmOpcodeKind::Teq:
                ctx.set_nz(read_reg(d, ctx, d.rn) ^ op2);
                break;

            case ArmOpcodeKind::Mul: {
                const std::uint32_t lhs = read_reg(d, ctx, d.mode == IsaMode::Arm ? d.rs : d.rn);
                const std::uint32_t rhs = read_reg(d, ctx, d.rm);
                const std::uint32_t r = lhs * rhs;
                ctx.gpr[d.rd] = r;
                if (update_flags) ctx.set_nz(r);
                break;
            }

            case ArmOpcodeKind::Mla: {
                const std::uint32_t lhs = read_reg(d, ctx, d.mode == IsaMode::Arm ? d.rs : d.rn);
                const std::uint32_t rhs = read_reg(d, ctx, d.rm);
                const std::uint32_t r = lhs * rhs + read_reg(d, ctx, d.rt2);
                ctx.gpr[d.rd] = r;
                if (update_flags) ctx.set_nz(r);
                break;
            }

            case ArmOpcodeKind::Mls: {
                const std::uint32_t lhs = read_reg(d, ctx, d.mode == IsaMode::Arm ? d.rs : d.rn);
                const std::uint32_t rhs = read_reg(d, ctx, d.rm);
                ctx.gpr[d.rd] = read_reg(d, ctx, d.rt2) - (lhs * rhs);
                break;
            }

            case ArmOpcodeKind::Umull: {
                const std::uint32_t lhs = read_reg(d, ctx, d.mode == IsaMode::Arm ? d.rs : d.rn);
                const std::uint32_t rhs = read_reg(d, ctx, d.rm);
                const std::uint64_t r = static_cast<std::uint64_t>(lhs) * static_cast<std::uint64_t>(rhs);
                ctx.gpr[d.rt2] = static_cast<std::uint32_t>(r);
                ctx.gpr[d.rd] = static_cast<std::uint32_t>(r >> 32u);
                if (update_flags) ctx.set_nz64(r);
                break;
            }

            case ArmOpcodeKind::Smull: {
                const std::int32_t lhs = static_cast<std::int32_t>(read_reg(d, ctx, d.mode == IsaMode::Arm ? d.rs : d.rn));
                const std::int32_t rhs = static_cast<std::int32_t>(read_reg(d, ctx, d.rm));
                const std::int64_t r = static_cast<std::int64_t>(lhs) * static_cast<std::int64_t>(rhs);
                ctx.gpr[d.rt2] = static_cast<std::uint32_t>(r);
                ctx.gpr[d.rd] = static_cast<std::uint32_t>(static_cast<std::uint64_t>(r) >> 32u);
                if (update_flags) ctx.set_nz64(static_cast<std::uint64_t>(r));
                break;
            }

            case ArmOpcodeKind::Udiv: {
                const std::uint32_t d_v = read_reg(d, ctx, d.rm);
                ctx.gpr[d.rd] = (d_v == 0u) ? 0u : (read_reg(d, ctx, d.rn) / d_v);
                break;
            }

            case ArmOpcodeKind::Sdiv: {
                const std::int32_t n_v = static_cast<std::int32_t>(read_reg(d, ctx, d.rn));
                const std::int32_t d_v = static_cast<std::int32_t>(read_reg(d, ctx, d.rm));
                ctx.gpr[d.rd] = (d_v == 0)
                                    ? 0u
                                    : ((n_v == INT32_MIN && d_v == -1)
                                           ? static_cast<std::uint32_t>(INT32_MIN)
                                           : static_cast<std::uint32_t>(n_v / d_v));
                break;
            }

            case ArmOpcodeKind::Clz:
                ctx.gpr[d.rd] = static_cast<std::uint32_t>(std::countl_zero(read_reg(d, ctx, d.rm)));
                break;

            case ArmOpcodeKind::Rev: {
                const std::uint32_t x = read_reg(d, ctx, d.rm);
                ctx.gpr[d.rd] = ((x >> 24u) & 0xFFu) | ((x >> 8u) & 0xFF00u) |
                                ((x & 0xFF00u) << 8u) | ((x & 0xFFu) << 24u);
                break;
            }

            case ArmOpcodeKind::Rev16: {
                const std::uint32_t x = read_reg(d, ctx, d.rm);
                ctx.gpr[d.rd] = ((x & 0xFF00FF00u) >> 8u) | ((x & 0x00FF00FFu) << 8u);
                break;
            }

            case ArmOpcodeKind::Uxtb:
                ctx.gpr[d.rd] = read_reg(d, ctx, d.rm) & 0xFFu;
                break;

            case ArmOpcodeKind::Uxth:
                ctx.gpr[d.rd] = read_reg(d, ctx, d.rm) & 0xFFFFu;
                break;

            case ArmOpcodeKind::Sxtb:
                ctx.gpr[d.rd] = static_cast<std::uint32_t>(static_cast<std::int8_t>(read_reg(d, ctx, d.rm) & 0xFFu));
                break;

            case ArmOpcodeKind::Sxth:
                ctx.gpr[d.rd] = static_cast<std::uint32_t>(static_cast<std::int16_t>(read_reg(d, ctx, d.rm) & 0xFFFFu));
                break;

            case ArmOpcodeKind::Ssat: {
                const std::int32_t val = static_cast<std::int32_t>(eval_shifted_rm(d, ctx));
                const std::uint32_t sat_bits = d.imm;
                if (sat_bits >= 32u) {
                    ctx.gpr[d.rd] = static_cast<std::uint32_t>(val);
                } else {
                    const std::int32_t max_val = static_cast<std::int32_t>((1u << (sat_bits - 1u)) - 1u);
                    const std::int32_t min_val = -max_val - 1;
                    ctx.gpr[d.rd] = static_cast<std::uint32_t>(std::clamp(val, min_val, max_val));
                }
                break;
            }

            case ArmOpcodeKind::Usat: {
                const std::int32_t val = static_cast<std::int32_t>(eval_shifted_rm(d, ctx));
                const std::uint32_t sat_bits = d.imm;
                const std::uint32_t max_val = (sat_bits >= 32u) ? 0xFFFFFFFFu : ((1u << sat_bits) - 1u);
                ctx.gpr[d.rd] = (val <= 0) ? 0u : std::min(static_cast<std::uint32_t>(val), max_val);
                break;
            }

            case ArmOpcodeKind::Ubfx:
            case ArmOpcodeKind::Sbfx: {
                const std::uint32_t width = d.imm;
                const std::uint32_t mask = (width >= 32u) ? 0xFFFFFFFFu : ((1u << width) - 1u);
                const std::uint32_t extracted = (read_reg(d, ctx, d.rm) >> d.shift_amount) & mask;
                ctx.gpr[d.rd] = (d.kind == ArmOpcodeKind::Ubfx)
                                    ? extracted
                                    : static_cast<std::uint32_t>(sign_extend(extracted, static_cast<int>(width)));
                break;
            }

            case ArmOpcodeKind::Bfi:
            case ArmOpcodeKind::Bfc: {
                const std::uint32_t lsb = d.shift_amount;
                const std::uint32_t msb = d.imm;
                const std::uint32_t width = (msb >= lsb) ? (msb - lsb + 1u) : 1u;
                const std::uint32_t raw_mask = (width >= 32u) ? 0xFFFFFFFFu : ((1u << width) - 1u);
                const std::uint32_t shifted_mask = raw_mask << lsb;
                if (d.kind == ArmOpcodeKind::Bfc) {
                    ctx.gpr[d.rd] &= ~shifted_mask;
                } else {
                    ctx.gpr[d.rd] = (ctx.gpr[d.rd] & ~shifted_mask) |
                                    ((read_reg(d, ctx, d.rm) & raw_mask) << lsb);
                }
                break;
            }

            case ArmOpcodeKind::Ldr:
            case ArmOpcodeKind::Ldrb:
            case ArmOpcodeKind::Ldrh:
            case ArmOpcodeKind::Ldrsb:
            case ArmOpcodeKind::Ldrsh: {
                const std::uint32_t ea = eval_ea(d, ctx);
                if (d.kind == ArmOpcodeKind::Ldr) ctx.gpr[d.rd] = mem.read32(ea);
                else if (d.kind == ArmOpcodeKind::Ldrb) ctx.gpr[d.rd] = mem.read8(ea);
                else if (d.kind == ArmOpcodeKind::Ldrh) ctx.gpr[d.rd] = mem.read16(ea);
                else if (d.kind == ArmOpcodeKind::Ldrsb)
                    ctx.gpr[d.rd] = static_cast<std::uint32_t>(static_cast<std::int8_t>(mem.read8(ea)));
                else
                    ctx.gpr[d.rd] = static_cast<std::uint32_t>(static_cast<std::int16_t>(mem.read16(ea)));
                apply_post_writeback(d, ctx);
                if (d.rd == 15u) {
                    ctx.branch_exchange(ctx.gpr[15]);
                    branched = true;
                }
                break;
            }

            case ArmOpcodeKind::Str:
            case ArmOpcodeKind::Strb:
            case ArmOpcodeKind::Strh: {
                const std::uint32_t ea = eval_ea(d, ctx);
                if (d.kind == ArmOpcodeKind::Str) mem.write32(ea, read_reg(d, ctx, d.rd));
                else if (d.kind == ArmOpcodeKind::Strb) mem.write8(ea, static_cast<std::uint8_t>(read_reg(d, ctx, d.rd)));
                else mem.write16(ea, static_cast<std::uint16_t>(read_reg(d, ctx, d.rd)));
                apply_post_writeback(d, ctx);
                break;
            }

            case ArmOpcodeKind::Ldrd: {
                const std::uint32_t ea = eval_ea(d, ctx);
                ctx.gpr[d.rd] = mem.read32(ea);
                ctx.gpr[d.rt2] = mem.read32(ea + 4u);
                apply_post_writeback(d, ctx);
                break;
            }

            case ArmOpcodeKind::Strd: {
                const std::uint32_t ea = eval_ea(d, ctx);
                mem.write32(ea, read_reg(d, ctx, d.rd));
                mem.write32(ea + 4u, read_reg(d, ctx, d.rt2));
                apply_post_writeback(d, ctx);
                break;
            }

            case ArmOpcodeKind::Ldrex: {
                const std::uint32_t ea = read_reg(d, ctx, d.rn) + d.imm;
                ctx.exclusive_addr = ea;
                ctx.exclusive_valid = true;
                ctx.gpr[d.rd] = mem.read32(ea);
                break;
            }

            case ArmOpcodeKind::Strex: {
                const std::uint32_t ea = read_reg(d, ctx, d.rn) + d.imm;
                if (ctx.exclusive_valid && ctx.exclusive_addr == ea) {
                    mem.write32(ea, read_reg(d, ctx, d.rm));
                    ctx.gpr[d.rd] = 0u;
                } else {
                    ctx.gpr[d.rd] = 1u;
                }
                ctx.exclusive_valid = false;
                break;
            }

            case ArmOpcodeKind::Ldm:
            case ArmOpcodeKind::Stm: {
                const bool is_load = (d.kind == ArmOpcodeKind::Ldm);
                int count = 0;
                for (int r = 0; r < 16; ++r) {
                    if ((d.reg_list & (1u << r)) != 0u) ++count;
                }
                const std::uint32_t span = static_cast<std::uint32_t>(count) * 4u;
                std::uint32_t addr = ctx.gpr[d.rn];
                if (!d.add_offset) {
                    addr = addr - span + (d.pre_index ? 0u : 4u);
                } else if (d.pre_index) {
                    addr += 4u;
                }
                for (int r = 0; r < 16; ++r) {
                    if ((d.reg_list & (1u << r)) == 0u) continue;
                    if (is_load) {
                        ctx.gpr[r] = mem.read32(addr);
                    } else {
                        mem.write32(addr, read_reg(d, ctx, static_cast<std::uint8_t>(r)));
                    }
                    addr += 4u;
                }
                if (d.writeback && !(is_load && (d.reg_list & (1u << d.rn)) != 0u)) {
                    if (d.add_offset) ctx.gpr[d.rn] += span;
                    else ctx.gpr[d.rn] -= span;
                }
                if (is_load && (d.reg_list & (1u << 15u)) != 0u) {
                    ctx.branch_exchange(ctx.gpr[15]);
                    branched = true;
                }
                break;
            }

            case ArmOpcodeKind::B:
                ctx.branch_exchange(encode_target(d.target_address, d.target_mode));
                branched = true;
                break;

            case ArmOpcodeKind::Bl:
            case ArmOpcodeKind::BlxImm: {
                const std::uint32_t ret_lr =
                    (d.address + d.byte_length) | (d.mode == IsaMode::Thumb ? 1u : 0u);
                ctx.set_lr(ret_lr);
                ctx.branch_exchange(encode_target(d.target_address, d.target_mode));
                branched = true;
                break;
            }

            case ArmOpcodeKind::Bx:
                ctx.branch_exchange(ctx.gpr[d.rm]);
                branched = true;
                break;

            case ArmOpcodeKind::BlxReg: {
                const std::uint32_t target = ctx.gpr[d.rm];
                const std::uint32_t ret_lr =
                    (d.address + d.byte_length) | (d.mode == IsaMode::Thumb ? 1u : 0u);
                ctx.set_lr(ret_lr);
                ctx.branch_exchange(target);
                branched = true;
                break;
            }

            case ArmOpcodeKind::Cbz:
            case ArmOpcodeKind::Cbnz: {
                const bool take = (d.kind == ArmOpcodeKind::Cbz) ? (ctx.gpr[d.rn] == 0u) : (ctx.gpr[d.rn] != 0u);
                if (take) {
                    ctx.branch_exchange(encode_target(d.target_address, IsaMode::Thumb));
                    branched = true;
                }
                break;
            }

            case ArmOpcodeKind::Tbb:
            case ArmOpcodeKind::Tbh: {
                const std::uint32_t base = (d.rn == 15u) ? (d.address + 4u) : ctx.gpr[d.rn];
                if (d.kind == ArmOpcodeKind::Tbb) {
                    const std::uint32_t off = mem.read8(base + ctx.gpr[d.rm]);
                    ctx.branch_exchange(((d.address + 4u + off * 2u) | 1u));
                } else {
                    const std::uint32_t off = mem.read16(base + (ctx.gpr[d.rm] << 1u));
                    ctx.branch_exchange(((d.address + 4u + off * 2u) | 1u));
                }
                branched = true;
                break;
            }

            case ArmOpcodeKind::Mrc:
                if (d.coproc == 15u && d.crn == 13u && d.crm == 0u && d.opc2 == 2u) {
                    ctx.gpr[d.rd] = ctx.tpidrurw;
                } else {
                    runtime.unsupported(d.address, d.raw, "MRC");
                    return result;
                }
                break;

            case ArmOpcodeKind::Mrs:
                ctx.gpr[d.rd] = ctx.cpsr();
                break;

            case ArmOpcodeKind::Vldr:
            case ArmOpcodeKind::Vstr: {
                const std::uint32_t base = read_reg(d, ctx, d.rn);
                const std::uint32_t ea = d.add_offset ? (base + d.imm) : (base - d.imm);
                if (d.kind == ArmOpcodeKind::Vldr) {
                    if (d.is_double) ctx.vfp.d[d.rd] = mem.read64(ea);
                    else ctx.vfp.u32[d.rd] = mem.read32(ea);
                } else {
                    if (d.is_double) mem.write64(ea, ctx.vfp.d[d.rd]);
                    else mem.write32(ea, ctx.vfp.u32[d.rd]);
                }
                break;
            }

            case ArmOpcodeKind::Vldm:
            case ArmOpcodeKind::Vstm: {
                const bool is_load = (d.kind == ArmOpcodeKind::Vldm);
                const std::uint32_t words = d.imm;
                const std::uint32_t bytes = words * 4u;
                const std::uint32_t base_s =
                    d.is_double ? static_cast<std::uint32_t>(d.rd) * 2u : static_cast<std::uint32_t>(d.rd);
                std::uint32_t addr = ctx.gpr[d.rn];
                if (!d.add_offset) addr -= bytes;
                for (std::uint32_t i = 0u; i < words; ++i) {
                    const std::uint32_t slot = (base_s + i) & 63u;
                    if (is_load) ctx.vfp.u32[slot] = mem.read32(addr + i * 4u);
                    else mem.write32(addr + i * 4u, ctx.vfp.u32[slot]);
                }
                if (d.writeback) {
                    if (d.add_offset) ctx.gpr[d.rn] += bytes;
                    else ctx.gpr[d.rn] -= bytes;
                }
                break;
            }

            case ArmOpcodeKind::VmovCore:
                if (d.vfp_scalar_lane && d.rt2 != 0u) {
                    if (d.vfp_to_arm) {
                        const std::uint64_t dv = ctx.vfp.d[d.rd];
                        ctx.gpr[d.rm] = static_cast<std::uint32_t>(dv);
                        ctx.gpr[d.rt2] = static_cast<std::uint32_t>(dv >> 32u);
                    } else {
                        ctx.vfp.d[d.rd] = static_cast<std::uint64_t>(ctx.gpr[d.rm]) |
                                          (static_cast<std::uint64_t>(ctx.gpr[d.rt2]) << 32u);
                    }
                } else if (d.vfp_scalar_lane) {
                    const std::uint32_t slot = static_cast<std::uint32_t>(d.rn) * 2u + d.vfp_lane;
                    if (d.vfp_to_arm) ctx.gpr[d.rd] = ctx.vfp.u32[slot];
                    else ctx.vfp.u32[slot] = ctx.gpr[d.rd];
                } else {
                    if (d.vfp_to_arm) ctx.gpr[d.rd] = ctx.vfp.u32[d.rn];
                    else ctx.vfp.u32[d.rn] = ctx.gpr[d.rd];
                }
                break;

            case ArmOpcodeKind::Vmov:
                if (d.uses_imm) {
                    if (d.is_double) ctx.vfp.dp[d.rd] = vfp_expand_imm64(d.imm);
                    else ctx.vfp.s[d.rd] = vfp_expand_imm32(d.imm);
                } else {
                    if (d.is_double) ctx.vfp.d[d.rd] = ctx.vfp.d[d.rm];
                    else ctx.vfp.u32[d.rd] = ctx.vfp.u32[d.rm];
                }
                break;

            case ArmOpcodeKind::Vadd:
                if (d.is_double) ctx.vfp.dp[d.rd] = ctx.vfp.dp[d.rn] + ctx.vfp.dp[d.rm];
                else ctx.vfp.s[d.rd] = ctx.vfp.s[d.rn] + ctx.vfp.s[d.rm];
                break;

            case ArmOpcodeKind::Vsub:
                if (d.is_double) ctx.vfp.dp[d.rd] = ctx.vfp.dp[d.rn] - ctx.vfp.dp[d.rm];
                else ctx.vfp.s[d.rd] = ctx.vfp.s[d.rn] - ctx.vfp.s[d.rm];
                break;

            case ArmOpcodeKind::Vmul:
                if (d.is_double) ctx.vfp.dp[d.rd] = ctx.vfp.dp[d.rn] * ctx.vfp.dp[d.rm];
                else ctx.vfp.s[d.rd] = ctx.vfp.s[d.rn] * ctx.vfp.s[d.rm];
                break;

            case ArmOpcodeKind::Vdiv:
                if (d.is_double) ctx.vfp.dp[d.rd] = ctx.vfp.dp[d.rn] / ctx.vfp.dp[d.rm];
                else ctx.vfp.s[d.rd] = ctx.vfp.s[d.rn] / ctx.vfp.s[d.rm];
                break;

            case ArmOpcodeKind::Vmla:
                if (d.is_double) ctx.vfp.dp[d.rd] += ctx.vfp.dp[d.rn] * ctx.vfp.dp[d.rm];
                else ctx.vfp.s[d.rd] += ctx.vfp.s[d.rn] * ctx.vfp.s[d.rm];
                break;

            case ArmOpcodeKind::Vmls:
                if (d.is_double) ctx.vfp.dp[d.rd] -= ctx.vfp.dp[d.rn] * ctx.vfp.dp[d.rm];
                else ctx.vfp.s[d.rd] -= ctx.vfp.s[d.rn] * ctx.vfp.s[d.rm];
                break;

            case ArmOpcodeKind::Vnmla:
                if (d.is_double) ctx.vfp.dp[d.rd] = -ctx.vfp.dp[d.rd] - (ctx.vfp.dp[d.rn] * ctx.vfp.dp[d.rm]);
                else ctx.vfp.s[d.rd] = -ctx.vfp.s[d.rd] - (ctx.vfp.s[d.rn] * ctx.vfp.s[d.rm]);
                break;

            case ArmOpcodeKind::Vnmls:
                if (d.is_double) ctx.vfp.dp[d.rd] = -ctx.vfp.dp[d.rd] + (ctx.vfp.dp[d.rn] * ctx.vfp.dp[d.rm]);
                else ctx.vfp.s[d.rd] = -ctx.vfp.s[d.rd] + (ctx.vfp.s[d.rn] * ctx.vfp.s[d.rm]);
                break;

            case ArmOpcodeKind::Vnmul:
                if (d.is_double) ctx.vfp.dp[d.rd] = -(ctx.vfp.dp[d.rn] * ctx.vfp.dp[d.rm]);
                else ctx.vfp.s[d.rd] = -(ctx.vfp.s[d.rn] * ctx.vfp.s[d.rm]);
                break;

            case ArmOpcodeKind::Vabs:
                if (d.is_double) ctx.vfp.dp[d.rd] = std::abs(ctx.vfp.dp[d.rm]);
                else ctx.vfp.s[d.rd] = std::abs(ctx.vfp.s[d.rm]);
                break;

            case ArmOpcodeKind::Vneg:
                if (d.is_double) ctx.vfp.dp[d.rd] = -ctx.vfp.dp[d.rm];
                else ctx.vfp.s[d.rd] = -ctx.vfp.s[d.rm];
                break;

            case ArmOpcodeKind::Vsqrt:
                if (d.is_double) ctx.vfp.dp[d.rd] = std::sqrt(ctx.vfp.dp[d.rm]);
                else ctx.vfp.s[d.rd] = std::sqrt(ctx.vfp.s[d.rm]);
                break;

            case ArmOpcodeKind::Vcmp:
                if (d.is_double) vfp_cmp_f64(ctx, ctx.vfp.dp[d.rd], d.vfp_cmp_zero ? 0.0 : ctx.vfp.dp[d.rm]);
                else vfp_cmp_f32(ctx, ctx.vfp.s[d.rd], d.vfp_cmp_zero ? 0.0f : ctx.vfp.s[d.rm]);
                break;

            case ArmOpcodeKind::Vmrs:
                if (d.rd == 15u) {
                    ctx.n = ((ctx.fpscr >> 31u) & 1u) != 0u;
                    ctx.z = ((ctx.fpscr >> 30u) & 1u) != 0u;
                    ctx.c = ((ctx.fpscr >> 29u) & 1u) != 0u;
                    ctx.v = ((ctx.fpscr >> 28u) & 1u) != 0u;
                } else {
                    ctx.gpr[d.rd] = ctx.fpscr;
                }
                break;

            case ArmOpcodeKind::Vcvt:
                vfp_exec_cvt(ctx, d.is_double, d.vfp_cvt_op, d.uses_imm, d.vfp_to_arm, d.rd, d.rm);
                break;

            case ArmOpcodeKind::Neon:
                exec_neon(ctx, fast_mem, d.raw);
                break;

            default:
                runtime.unsupported(d.address, d.raw, opcode_name(d.kind));
                return result;
            }
        }

        if (!branched) {
            ctx.set_pc(aligned_pc + d.byte_length);
        }
        if (in_it_block) {
            advance_it_state(ctx.it_state);
        }
        prev_pc = aligned_pc;
        prev_raw = d.raw;
        ++result.steps;
    }

    return result;
}

} // namespace vitarecomp
