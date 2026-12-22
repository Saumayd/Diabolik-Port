#pragma once

#include <array>
#include <cstdint>

namespace vitarecomp {

// ARMv7-A / Thumb-2 / VFPv3-D32 guest CPU context.
struct ArmContext {
    // GPRs: r0..r12, r13 (sp), r14 (lr), r15 (pc)
    std::array<std::uint32_t, 16> gpr{};

    // Decomposed APSR/CPSR status bits for fast branch and arithmetic evaluation.
    bool n{false};     // Negative
    bool z{false};     // Zero
    bool c{false};     // Carry
    bool v{false};     // Overflow
    bool thumb{false}; // CPSR.T (Thumb execution state)
    std::uint8_t it_state{0};

    // VFPv3-D32 / NEON register bank:
    // d[0..31] are 64-bit registers; s[0..31] alias d[0..15] low/high halves.
    union VfpBank {
        std::array<std::uint64_t, 32> d;
        std::array<double, 32> dp;
        std::array<float, 64> s;
        std::array<std::uint32_t, 64> u32;
        constexpr VfpBank() noexcept : d{} {}
    } vfp;

    std::uint32_t fpscr{0};
    // CP15 TPIDRURW (User Read/Write Thread ID Register): Vita TLS pointer.
    std::uint32_t tpidrurw{0};
    // Exclusive monitor state for LDREX / STREX.
    std::uint32_t exclusive_addr{0};
    bool exclusive_valid{false};

    [[nodiscard]] std::uint32_t sp() const noexcept { return gpr[13]; }
    void set_sp(std::uint32_t value) noexcept { gpr[13] = value; }
    [[nodiscard]] std::uint32_t lr() const noexcept { return gpr[14]; }
    void set_lr(std::uint32_t value) noexcept { gpr[14] = value; }
    [[nodiscard]] std::uint32_t pc() const noexcept { return gpr[15]; }
    void set_pc(std::uint32_t value) noexcept { gpr[15] = value; }

    // Interworking branch (BX / BLX / POP {..., pc} / LDR pc, ...).
    void branch_exchange(std::uint32_t target) noexcept {
        thumb = (target & 1u) != 0u;
        gpr[15] = target & ~1u;
    }

    // Current execution address with Thumb bit encoded in bit 0 (for function lookup/calls).
    [[nodiscard]] std::uint32_t encoded_pc() const noexcept {
        return thumb ? (gpr[15] | 1u) : (gpr[15] & ~3u);
    }

    [[nodiscard]] std::uint32_t cpsr() const noexcept {
        std::uint32_t val = 0x10u; // User mode
        if (n) val |= (1u << 31);
        if (z) val |= (1u << 30);
        if (c) val |= (1u << 29);
        if (v) val |= (1u << 28);
        if (thumb) val |= (1u << 5);
        return val;
    }

    void set_cpsr(std::uint32_t val) noexcept {
        n = (val & (1u << 31)) != 0u;
        z = (val & (1u << 30)) != 0u;
        c = (val & (1u << 29)) != 0u;
        v = (val & (1u << 28)) != 0u;
        thumb = (val & (1u << 5)) != 0u;
    }

    void set_nz(std::uint32_t result) noexcept {
        n = (result & 0x80000000u) != 0u;
        z = (result == 0u);
    }

    void set_nz64(std::uint64_t result) noexcept {
        n = (result & 0x8000000000000000ull) != 0ull;
        z = (result == 0ull);
    }

    [[nodiscard]] bool condition_passed(std::uint8_t cond) const noexcept {
        switch (cond & 0xFu) {
        case 0x0u: return z;                      // EQ
        case 0x1u: return !z;                     // NE
        case 0x2u: return c;                      // CS / HS
        case 0x3u: return !c;                     // CC / LO
        case 0x4u: return n;                      // MI
        case 0x5u: return !n;                     // PL
        case 0x6u: return v;                      // VS
        case 0x7u: return !v;                     // VC
        case 0x8u: return c && !z;                // HI
        case 0x9u: return !c || z;                // LS
        case 0xAu: return n == v;                 // GE
        case 0xBu: return n != v;                 // LT
        case 0xCu: return !z && (n == v);         // GT
        case 0xDu: return z || (n != v);          // LE
        case 0xEu: return true;                   // AL
        case 0xFu: return true;                   // NV / Unconditional
        default: return true;
        }
    }

    // IT block state management.
    // mask bits: bit[0] = 1 means 2 instructions follow, 0 means 1 instruction;
    // bits[3:1] = condition inversion for subsequent instructions (0=same as first, 1=inverse).
    void set_it_state(std::uint8_t first_cond, std::uint8_t mask) noexcept {
        const std::uint8_t count = (mask & 1u) ? 2u : 1u;
        it_state = ((first_cond & 0xFu) << 4u) | (count & 0xFu) | ((mask & 0xEu) << 4u);
    }

    [[nodiscard]] bool it_active() const noexcept {
        return (it_state & 0x0Fu) != 0u;
    }

    [[nodiscard]] std::uint8_t it_condition() const noexcept {
        return static_cast<std::uint8_t>((it_state >> 4u) & 0xFu);
    }

    [[nodiscard]] bool it_invert_next() const noexcept {
        return (it_state & 0x80u) != 0u;
    }

    void it_advance() noexcept {
        if (it_state != 0u) {
            const std::uint8_t count = (it_state & 0x0Fu) - 1u;
            const std::uint8_t cond_inv = (it_state & 0xE0u);
            const std::uint8_t cond = (it_state & 0x10u) ? (it_state >> 4u) & 0xFu : 0xEu;
            it_state = (cond_inv | (cond << 4u)) | (count & 0x0Fu);
        }
    }
};

} // namespace vitarecomp
