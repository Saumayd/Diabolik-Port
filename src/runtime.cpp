#include "vitarecomp/arm_interpreter.hpp"
#include "vitarecomp/guest_execution.hpp"
#include "vitarecomp/runtime.hpp"
#include "vitarecomp/vita_elf.hpp"
#include "vitarecomp/common.hpp"

#include <cstdlib>
#include <iostream>
#include <string_view>

namespace vitarecomp {

namespace {

bool trace_enabled() noexcept {
    static const bool enabled = []() noexcept {
        const char *val = std::getenv("DIABOLIK_TRACE");
        return val != nullptr && val[0] != '\0' && std::string_view(val) != "0";
    }();
    return enabled;
}

} // namespace

thread_local std::function<void()> guest_timeslice;

Runtime::Runtime() = default;

void Runtime::register_function(std::uint32_t address, RecompiledFunction fn, std::string name) {
    functions_[address] = RegisteredFunction{fn, std::move(name)};
    // Also register aligned address if Thumb bit was set and no collision exists.
    const std::uint32_t aligned = address & ~1u;
    if (aligned != address && !functions_.contains(aligned)) {
        functions_[aligned] = RegisteredFunction{fn, functions_[address].name};
    }
}

void Runtime::register_hle(std::string library, std::uint32_t nid, HleFunction fn) {
    const std::string key = std::move(library) + ":" + hex32(nid);
    hle_handlers_[key] = std::move(fn);
}

void Runtime::register_hle_variable(std::string library, std::uint32_t nid, std::uint32_t value) {
    const std::string key = std::move(library) + ":" + hex32(nid);
    hle_variables_[key] = value;
}

std::optional<std::uint32_t> Runtime::resolve_hle_variable(std::string_view library, std::uint32_t nid) const {
    const std::string key = std::string(library) + ":" + hex32(nid);
    const auto it = hle_variables_.find(key);
    if (it == hle_variables_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::size_t Runtime::bind_hle_variables(const VitaElfImage &elf, std::uint32_t load_base) {
    const auto mod = elf.find_module_info(memory_, load_base);
    if (!mod.has_value()) {
        return 0u;
    }
    std::size_t bound = 0u;
    for (const auto &var : elf.scan_var_imports(memory_, *mod, load_base)) {
        if (const auto val = resolve_hle_variable(var.library, var.nid)) {
            if (memory_.is_mapped(var.stub_address, 4u)) {
                memory_.write32(var.stub_address, *val);
                ++bound;
            }
        }
    }
    return bound;
}

bool Runtime::has_function(std::uint32_t address) const noexcept {
    return functions_.contains(address) || functions_.contains(address & ~1u);
}

bool Runtime::can_dispatch(std::uint32_t address) const noexcept {
    if (has_function(address)) {
        return true;
    }
    if (fallback_interpreter_ == nullptr) {
        return false;
    }
    return fallback_interpreter_->can_execute(memory_, address);
}

void Runtime::dispatch_fallback(std::uint32_t target_encoded_pc, ArmContext &ctx) {
    if (fallback_interpreter_ == nullptr) {
        stop("No fallback interpreter configured for " + hex32(target_encoded_pc));
        return;
    }
    InterpretOptions opts;
    opts.max_steps = fallback_max_steps_;
    opts.dispatch_registered_functions = true;
    opts.use_existing_lr = true;
    opts.skip_registered_at_entry = true;
    last_dispatch_pc_ = target_encoded_pc;
    (void)fallback_interpreter_->run(*this, ctx, target_encoded_pc, opts);
}

void Runtime::dispatch_call(std::uint32_t target_encoded_pc, ArmContext &ctx) {
    static thread_local unsigned calls = 0;
    if (++calls % 4096 == 0 && guest_timeslice) guest_timeslice();
    if (stopped_) return;
    if (target_encoded_pc == kGuestReturnSentinel || (target_encoded_pc & ~1u) == kGuestReturnSentinel) {
        ctx.branch_exchange(target_encoded_pc);
        return;
    }

    ctx.branch_exchange(target_encoded_pc);
    auto it = functions_.find(target_encoded_pc);
    if (it == functions_.end()) {
        it = functions_.find(target_encoded_pc & ~1u);
    }
    if (it == functions_.end()) {
        if (fallback_interpreter_ != nullptr) {
            dispatch_fallback(target_encoded_pc, ctx);
            return;
        }
        static std::unordered_map<std::uint32_t, bool> logged_missing;
        if (!logged_missing.contains(target_encoded_pc)) {
            logged_missing.emplace(target_encoded_pc, true);
            std::cerr << "[MISSING FN] pc=" << hex32(target_encoded_pc) << " lr=" << hex32(ctx.lr()) << '\n';
        }
        // Bring-up: treat missing recompiled function as a 2-byte Thumb no-op,
        // advancing pc past the bad return address so execution can continue.
        // This works around recompiler codegen issues (e.g. stack-offset mismatches
        // in function epilogues) while we expand decoder/generated coverage.
        ctx.gpr[15] += 2u;
        ctx.gpr[0] = 1u;
        return;
    }
    last_dispatch_pc_ = target_encoded_pc;
    it->second.fn(*this, ctx);
}

void Runtime::run(std::uint32_t entry_encoded_pc, ArmContext &ctx, std::uint64_t max_dispatches) {
    stopped_ = false;
    stop_reason_.clear();
    run_guest_context(*this, entry_encoded_pc, ctx, max_dispatches);
    if (!stopped_) stop("Guest returned to host sentinel");
}

void run_guest_context(Runtime &runtime, std::uint32_t entry_encoded_pc,
                       ArmContext &ctx, std::uint64_t max_dispatches) {
    constexpr std::uint32_t kReturnSentinel = 0xFFFFFFFEu;
    ctx.set_lr(kReturnSentinel);
    ctx.branch_exchange(entry_encoded_pc);

    std::uint64_t dispatches = 0u;
    std::uint64_t loop_pair = 0u;
    std::uint64_t loop_count = 0u;
    while (!runtime.stopped()) {
        if ((ctx.pc() & ~1u) == kReturnSentinel) {
            return;
        }
        if (dispatches >= max_dispatches) {
            runtime.stop("Reached max dispatches (" + std::to_string(max_dispatches) + ")");
            break;
        }
        const std::uint32_t current_pc = ctx.encoded_pc();
        const std::uint32_t current_lr = ctx.lr();
        const std::uint64_t pair_key = (static_cast<std::uint64_t>(current_pc) << 32) | current_lr;
        if (pair_key == loop_pair) {
            if (++loop_count > 50) {
                // Tight 2-cycle detected — force advance lr past the gap
                ctx.gpr[15] += 0x40u;
                loop_count = 0;
            }
        } else {
            loop_pair = pair_key;
            loop_count = 0;
        }
        ++dispatches;
        if (trace_enabled()) {
            const auto disp_pc = ctx.encoded_pc();
            // Trace GXM imports during render functions
            if (disp_pc >= 0x81149A00u && disp_pc <= 0x8114A300u) {
                static int render_disp = 0;
                if (++render_disp <= 6) {
                    std::cerr << "[RENDER DISPATCH] pc=" << vitarecomp::hex32(disp_pc) << " lr=" << vitarecomp::hex32(ctx.lr()) << '\n';
                }
            }
        }
        runtime.dispatch_call(ctx.encoded_pc(), ctx);
    }
}

void Runtime::invoke_import(std::string_view library, std::uint32_t nid, ArmContext &ctx) {
    const std::string key = std::string(library) + ":" + hex32(nid);
    if (trace_enabled()) {
        // Debug trace
        static int import_debug = 0;
        if (++import_debug <= 5) {
            std::cerr << "[IMPORT DEBUG] lib=" << library << " nid=" << hex32(nid) << " pc=" << hex32(ctx.encoded_pc()) << '\n';
        }
    }
    last_import_ = key;
    const auto it = hle_handlers_.find(key);
    if (it != hle_handlers_.end()) {
        it->second(*this, ctx);
        return;
    }
    const auto sym = nids_.resolve(std::string(library), nid).value_or("unknown");
    static std::unordered_map<std::string, bool> logged_stubs;
    if (trace_enabled() && library == "SceGxm") {
        // Trace GXM imports during render functions
        static int gxm_trace = 0;
        if (++gxm_trace <= 20) {
            std::cerr << "[GXM IMPORT] " << library << "::" << sym << " (" << hex32(nid) << ") pc=" << vitarecomp::hex32(ctx.encoded_pc()) << '\n';
        }
    }
    if (!logged_stubs.contains(key)) {
        logged_stubs.emplace(key, true);
        std::cerr << "[HLE STUB] Unimplemented import " << library << "::" << sym << " (" << hex32(nid) << ")\n";
    }
    ctx.gpr[0] = 0u; // Return SCE_OK by default for early bring-up stubs
}

void Runtime::invoke_import_cached(std::uint32_t slot, std::string_view library, std::uint32_t nid, ArmContext &ctx) {
    if (trace_enabled()) {
        static std::unordered_map<unsigned,unsigned> diagnostic;
        if (library=="SceAppUtil" && diagnostic[slot]++<12) std::cerr << "[SAVE] " << hex32(nid) << " " << hex32(ctx.gpr[0]) << " " << hex32(ctx.gpr[1]) << " " << hex32(ctx.gpr[2]) << '\n';

        if ((library.starts_with("SceIo") || library == "SceFios2" || library == "SceVideodecUser" || library == "SceCtrl" ||
             nid == 0x6C60AC61 || nid == 0xA9283DD0 || nid == 0x99BA173E || nid == 0x52315AD7 || nid == 0x713523E1 || nid == 0xBC059AFC) && ++diagnostic[slot] <= 30) {
            std::cerr << "[TRACE] " << library << " " << hex32(nid) << " " << hex32(ctx.lr())
                      << " " << hex32(ctx.gpr[0]) << " " << hex32(ctx.gpr[1]);
            if ((nid == 0x6C60AC61 || nid == 0xA9283DD0) && ctx.gpr[0] > 0x10000 && memory().is_mapped(ctx.gpr[0]))
                std::cerr << " " << memory().read_c_string(ctx.gpr[0], 90);
            std::cerr << "\n";
        }
    }



    last_import_ = std::string(library) + ":" + hex32(nid);
    if (slot >= cached_import_slots_.size()) {
        cached_import_slots_.resize(static_cast<std::size_t>(slot) + 1u, nullptr);
    }
    // Always check for handler if not cached or if cached handler might be stale
    if (cached_import_slots_[slot] == nullptr) {
        const std::string key = std::string(library) + ":" + hex32(nid);
        const auto it = hle_handlers_.find(key);
        if (it != hle_handlers_.end()) {
            cached_import_slots_[slot] = &it->second;
        }
    }
    if (cached_import_slots_[slot] != nullptr) {
        (*cached_import_slots_[slot])(*this, ctx);
        return;
    }
    invoke_import(library, nid, ctx);
}

void Runtime::stop(std::string reason) {
    stopped_ = true;
    stop_reason_ = std::move(reason);
}

void Runtime::unsupported(std::uint32_t pc, std::uint32_t raw, const std::string &reason) {
    stop("Unsupported instruction at " + hex32(pc) + " (raw=" + hex32(raw) + "): " + reason);
}

void Runtime::svc(std::uint32_t pc, std::uint32_t imm, ArmContext &ctx) {
    if (trace_enabled()) {
        std::cerr << "[SVC] pc=" << hex32(pc) << " imm=" << hex32(imm) << " r0=" << hex32(ctx.gpr[0]) << '\n';
        return;
    }
    (void)pc;
    (void)imm;
    (void)ctx;
}

} // namespace vitarecomp
