#pragma once

#include <cstdint>
#include <functional>

namespace vitarecomp {

class Runtime;
struct ArmContext;

// While a guest thread owns the CPU, periodically let other runnable threads execute.
extern thread_local std::function<void()> guest_timeslice;

// Run a fresh guest context. A normal return leaves the shared runtime active.
void run_guest_context(Runtime &runtime, std::uint32_t entry, ArmContext &ctx,
                       std::uint64_t max_dispatches);

} // namespace vitarecomp
