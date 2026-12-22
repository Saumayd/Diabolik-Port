#pragma once

#include "vitarecomp/arm_decoder.hpp"
#include "vitarecomp/vita_elf.hpp"

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace vitarecomp {

struct ExecutableRange {
    std::uint32_t start{};
    std::uint32_t end{};
};

struct FunctionSeed {
    std::uint32_t address{}; // Encoded address: bit 0 = 1 if Thumb, 0 if ARM
    std::string name;
    std::string source;
};

struct AnalyzedFunction {
    std::uint32_t entry{}; // Encoded address (bit 0 = Thumb)
    IsaMode entry_mode{IsaMode::Arm};
    std::string name;
    std::set<std::uint32_t> instruction_addresses;
    std::set<std::uint32_t> block_starts;
    std::set<std::uint32_t> direct_calls;
    std::set<std::uint32_t> indirect_branch_sites;
    std::map<std::uint32_t, std::vector<std::uint32_t>> jump_tables;
    std::vector<DecodedArmInsn> instructions;
    std::size_t unsupported_count{};
    bool is_import_stub{false};
    bool truncated{false};
};

struct ProgramAnalysis {
    std::vector<ExecutableRange> executable_ranges;
    std::map<std::uint32_t, FunctionSeed> seeds;
    std::vector<AnalyzedFunction> functions;
    std::unordered_map<std::uint32_t, VitaImport> import_stubs;
    std::size_t total_instructions{};
    std::size_t total_unsupported{};
};

[[nodiscard]] bool is_executable_address(const std::vector<ExecutableRange> &ranges, std::uint32_t address) noexcept;

[[nodiscard]] ProgramAnalysis analyze_program(const VitaElfImage &elf, const GuestMemory &memory,
    std::uint32_t load_base = kDefaultVitaLoadBase,
    const std::vector<FunctionSeed> &extra_seeds = {},
    std::size_t max_insns_per_function = 65536u);

} // namespace vitarecomp
