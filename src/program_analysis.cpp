#include "vitarecomp/program_analysis.hpp"
#include "vitarecomp/common.hpp"

#include <algorithm>
#include <bit>
#include <deque>
#include <set>

namespace vitarecomp {

namespace {

std::uint32_t align_pc(std::uint32_t addr, IsaMode mode) noexcept {
    return mode == IsaMode::Thumb ? (addr & ~1u) : (addr & ~3u);
}

std::uint32_t encode_pc(std::uint32_t addr, IsaMode mode) noexcept {
    return mode == IsaMode::Thumb ? (addr | 1u) : (addr & ~3u);
}

IsaMode mode_of(std::uint32_t encoded_addr) noexcept {
    return (encoded_addr & 1u) != 0u ? IsaMode::Thumb : IsaMode::Arm;
}

DecodedArmInsn decode_at(const GuestMemory &memory, std::uint32_t addr, IsaMode mode) {
    if (mode == IsaMode::Arm) {
        return decode_arm32(addr, memory.read32(addr));
    }
    const std::uint16_t hw1 = memory.read16(addr);
    if (is_thumb32_prefix(hw1) && memory.is_mapped(addr + 2u, 2u)) {
        const std::uint16_t hw2 = memory.read16(addr + 2u);
        return decode_thumb(addr, hw1, hw2);
    }
    return decode_thumb(addr, hw1, 0u);
}

} // namespace

bool is_executable_address(const std::vector<ExecutableRange> &ranges, std::uint32_t address) noexcept {
    const std::uint32_t aligned = address & ~1u;
    for (const auto &r : ranges) {
        if (aligned >= r.start && aligned < r.end) return true;
    }
    return false;
}

ProgramAnalysis analyze_program(const VitaElfImage &elf, const GuestMemory &memory, std::uint32_t load_base,
    const std::vector<FunctionSeed> &extra_seeds, std::size_t max_insns_per_function) {
    ProgramAnalysis out;

    // Collect executable ranges from PF_X PT_LOAD segments, and merge with .text/.sceStub.text sections.
    for (std::size_t i = 0; i < elf.segments().size(); ++i) {
        const auto &seg = elf.segments()[i];
        if (seg.type == kPtLoad && (seg.flags & 1u) != 0u && seg.memory_size > 0u) {
            const std::uint32_t base = elf.segment_runtime_address(i, load_base);
            out.executable_ranges.push_back({base, base + seg.memory_size});
        }
    }
    if (out.executable_ranges.empty()) {
        for (const auto &sec : elf.sections()) {
            if ((sec.flags & 4u) != 0u && sec.size > 0u && sec.address != 0u) {
                out.executable_ranges.push_back({sec.address, sec.address + sec.size});
            }
        }
    }

    // Collect Vita import stubs so BL calls to stubs aren't mistakenly lifted as user code.
    if (const auto mod = elf.find_module_info(memory, load_base)) {
        const auto imports = elf.scan_imports(memory, *mod, load_base);
        for (const auto &imp : imports) {
            if (imp.stub_address != 0u) {
                out.import_stubs[imp.stub_address & ~1u] = imp;
            }
        }
    }

    auto add_seed = [&](std::uint32_t encoded_addr, std::string name, std::string source) {
        if (encoded_addr == 0u) return;
        const std::uint32_t aligned = encoded_addr & ~1u;
        if (out.import_stubs.contains(aligned)) return;
        if (!is_executable_address(out.executable_ranges, aligned)) return;
        if (!memory.is_mapped(aligned, 2u)) return;
        if (!out.seeds.contains(encoded_addr)) {
            out.seeds.emplace(encoded_addr, FunctionSeed{encoded_addr, std::move(name), std::move(source)});
        }
    };

    const std::uint32_t entry = elf.effective_entry(memory, load_base);

    // Seed all functions from SceModuleInfo .ARM.exidx table (exidx_start..exidx_end),
    // where each 8-byte entry encodes a PREL31 offset whose bit 0 specifies Thumb(1)/ARM(0).
    if (const auto mod = elf.find_module_info(memory, load_base)) {
        if (mod->exidx_start != 0u && mod->exidx_end > mod->exidx_start) {
            for (std::uint32_t ea = mod->exidx_start; ea + 8u <= mod->exidx_end; ea += 8u) {
                if (!memory.is_mapped(ea, 8u)) break;
                const std::uint32_t w0 = memory.read32(ea);
                const std::int32_t rel = sign_extend(w0 & 0x7FFFFFFFu, 31);
                const std::uint32_t fn_addr = static_cast<std::uint32_t>(static_cast<std::int32_t>(ea) + rel);
                const std::uint32_t aligned = fn_addr & ~1u;
                if (!out.import_stubs.contains(aligned)) {
                    const bool is_entry = (aligned == (entry & ~1u));
                    add_seed(fn_addr, is_entry ? "module_start" : ("sub_" + hex32(aligned).substr(2)),
                        is_entry ? "elf_entry_exidx" : "arm_exidx");
                }
            }
        }
    }

    if (entry != 0u) {
        const std::uint32_t aligned_entry = entry & ~1u;
        if (!out.seeds.contains(aligned_entry) && !out.seeds.contains(aligned_entry | 1u)) {
            add_seed(entry, "module_start", "elf_entry");
        }
    }

    // Seed .init_array / .fini_array function pointers if present.
    for (const auto &sec : elf.sections()) {
        if ((sec.name == ".init_array" || sec.name == ".fini_array") && sec.address != 0u && sec.size >= 4u) {
            for (std::uint32_t off = 0; off + 4u <= sec.size; off += 4u) {
                const std::uint32_t addr = sec.address + off;
                if (memory.is_mapped(addr, 4u)) {
                    const std::uint32_t fn_ptr = memory.read32(addr);
                    add_seed(fn_ptr, "init_" + hex32(fn_ptr & ~1u).substr(2), sec.name);
                }
            }
        }
    }

    for (const auto &s : extra_seeds) {
        add_seed(s.address, s.name, s.source);
    }

    std::deque<std::uint32_t> func_queue;
    std::set<std::uint32_t> visited_funcs;
    for (const auto &[addr, seed] : out.seeds) {
        func_queue.push_back(addr);
    }

    while (!func_queue.empty()) {
        const std::uint32_t func_entry = func_queue.front();
        func_queue.pop_front();
        if (!visited_funcs.insert(func_entry).second) continue;

        AnalyzedFunction fn;
        fn.entry = func_entry;
        fn.entry_mode = mode_of(func_entry);
        const auto seed_it = out.seeds.find(func_entry);
        fn.name = (seed_it != out.seeds.end() && !seed_it->second.name.empty())
                      ? seed_it->second.name
                      : ("sub_" + hex32(func_entry & ~1u).substr(2));

        std::deque<std::uint32_t> pc_queue;
        std::set<std::uint32_t> visited_insns;
        const std::uint32_t entry_aligned = align_pc(func_entry, fn.entry_mode);
        pc_queue.push_back(entry_aligned);
        fn.block_starts.insert(entry_aligned);

        while (!pc_queue.empty()) {
            std::uint32_t pc = pc_queue.front();
            pc_queue.pop_front();

            // Active Thumb-2 IT block state for sequential walk
            std::uint8_t it_remaining = 0u;
            std::uint8_t it_firstcond = 0u;
            std::uint8_t it_mask = 0u;
            std::uint8_t it_total = 0u;
            std::vector<DecodedArmInsn> block_history;

            while (true) {
                if (fn.instructions.size() >= max_insns_per_function) {
                    fn.truncated = true;
                    break;
                }
                if (visited_insns.contains(pc)) break;
                if (!is_executable_address(out.executable_ranges, pc)) break;
                const std::size_t min_len = (fn.entry_mode == IsaMode::Arm) ? 4u : 2u;
                if (!memory.is_mapped(pc, min_len)) break;

                DecodedArmInsn d = decode_at(memory, pc, fn.entry_mode);
                if (d.byte_length == 4u && !memory.is_mapped(pc, 4u)) break;

                // Apply active Thumb IT condition if inside an IT block.
                if (it_remaining > 0u) {
                    const std::uint8_t slot = it_total - it_remaining;
                    std::uint8_t cond_val = it_firstcond;
                    if (slot > 0u) {
                        const std::uint8_t bit = (it_mask >> (4u - slot)) & 1u;
                        cond_val = static_cast<std::uint8_t>((it_firstcond & ~1u) | bit);
                    }
                    d.cond = static_cast<ArmCondition>(cond_val);
                    d.inside_it = true;
                    d.is_unconditional_branch = false;
                    --it_remaining;
                } else if (d.kind == ArmOpcodeKind::It && d.it_mask != 0u) {
                    it_firstcond = d.it_firstcond;
                    it_mask = d.it_mask;
                    it_total = static_cast<std::uint8_t>(4u - std::countr_zero(static_cast<unsigned>(d.it_mask)));
                    it_remaining = it_total;
                }

                visited_insns.insert(pc);
                fn.instruction_addresses.insert(pc);
                fn.instructions.push_back(d);
                block_history.push_back(d);
                if (d.kind == ArmOpcodeKind::Undef) ++fn.unsupported_count;

                // Recover TBB/TBH switch targets when base is PC (r15).
                if ((d.kind == ArmOpcodeKind::Tbb || d.kind == ArmOpcodeKind::Tbh) && d.rn == 15u) {
                    const std::uint32_t table_base = d.address + 4u;
                    const std::uint32_t stride = (d.kind == ArmOpcodeKind::Tbh) ? 2u : 1u;
                    std::uint32_t min_target = 0xFFFFFFFFu;
                    std::vector<std::uint32_t> targets;
                    for (std::uint32_t idx = 0u; idx < 256u; ++idx) {
                        const std::uint32_t entry_addr = table_base + idx * stride;
                        if (entry_addr >= min_target) break;
                        if (!memory.is_mapped(entry_addr, stride)) break;
                        const std::uint32_t off = (stride == 2u) ? memory.read16(entry_addr) : memory.read8(entry_addr);
                        const std::uint32_t tgt = table_base + off * 2u;
                        if (off == 0u || !is_executable_address(out.executable_ranges, tgt)) break;
                        // Jump table targets must lie past the current table entry and within the function.
                        if (tgt < entry_addr + stride || tgt - table_base > 0x20000u) break;
                        min_target = std::min(min_target, tgt);
                        targets.push_back(tgt);
                        fn.block_starts.insert(tgt);
                        if (!visited_insns.contains(tgt)) pc_queue.push_back(tgt);
                    }
                    if (!targets.empty()) {
                        fn.jump_tables[d.address] = std::move(targets);
                    }
                }

                if (d.has_branch_target) {
                    const std::uint32_t encoded_target = encode_pc(d.target_address, d.target_mode);
                    const std::uint32_t aligned_target = align_pc(d.target_address, d.target_mode);
                    if (d.is_call) {
                        fn.direct_calls.insert(encoded_target);
                        if (!out.import_stubs.contains(aligned_target) && !visited_funcs.contains(encoded_target)) {
                            add_seed(encoded_target, "sub_" + hex32(aligned_target).substr(2), "direct_call");
                            if (out.seeds.contains(encoded_target)) {
                                func_queue.push_back(encoded_target);
                            }
                        }
                    } else {
                        if (d.target_mode == fn.entry_mode && is_executable_address(out.executable_ranges, aligned_target)) {
                            fn.block_starts.insert(aligned_target);
                            if (!visited_insns.contains(aligned_target)) {
                                pc_queue.push_back(aligned_target);
                            }
                        }
                    }
                }

                if (d.is_indirect_branch) {
                    fn.indirect_branch_sites.insert(pc);
                }

                if (d.is_unconditional_branch || (d.is_return && !d.inside_it && d.cond == ArmCondition::Al)) {
                    break;
                }

                const std::uint32_t next_pc = pc + d.byte_length;
                if (d.has_branch_target && !d.is_call) {
                    fn.block_starts.insert(next_pc);
                }
                pc = next_pc;
            }
        }

        std::sort(fn.instructions.begin(), fn.instructions.end(),
            [](const DecodedArmInsn &a, const DecodedArmInsn &b) { return a.address < b.address; });

        out.total_instructions += fn.instructions.size();
        out.total_unsupported += fn.unsupported_count;
        out.functions.push_back(std::move(fn));
    }

    std::sort(out.functions.begin(), out.functions.end(),
        [](const AnalyzedFunction &a, const AnalyzedFunction &b) { return a.entry < b.entry; });
    return out;
}

} // namespace vitarecomp
