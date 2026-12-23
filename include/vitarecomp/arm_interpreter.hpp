#pragma once

#include "vitarecomp/arm_context.hpp"
#include "vitarecomp/runtime.hpp"
#include "vitarecomp/vita_elf.hpp"

#include <cstdint>
#include <unordered_map>

namespace vitarecomp {

struct InterpretOptions {
    std::uint64_t max_steps{10'000'000u};
    bool dispatch_registered_functions{true};
    bool use_existing_lr{false};
    bool skip_registered_at_entry{false};
};

struct InterpretResult {
    std::uint64_t steps{0u};
    bool returned_to_sentinel{false};
};

// Host-only ARMv7 / Thumb-2 interpreter operating directly on GuestMemory
// without requiring compiled AOT generated translation units.
class ArmInterpreter {
public:
    void register_import_stub(const VitaImport &import_entry);
    void register_import_stubs(const VitaElfImage &elf, const GuestMemory &memory,
                               std::uint32_t load_base = kDefaultVitaLoadBase);

    [[nodiscard]] bool has_import_stub(std::uint32_t address) const noexcept;
    [[nodiscard]] bool can_execute(const GuestMemory &memory, std::uint32_t encoded_pc) const noexcept;

    InterpretResult run(Runtime &runtime, ArmContext &ctx, std::uint32_t entry_encoded_pc,
                        const InterpretOptions &options = {}) const;

private:
    std::unordered_map<std::uint32_t, VitaImport> import_stubs_;
};

} // namespace vitarecomp
