#pragma once

#include "vitarecomp/arm_context.hpp"
#include "vitarecomp/guest_memory.hpp"
#include "vitarecomp/nid_registry.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vitarecomp {

class ArmInterpreter;
class VitaElfImage;

class Runtime {
public:
    using RecompiledFunction = void (*)(Runtime &, ArmContext &);
    using HleFunction = std::function<void(Runtime &, ArmContext &)>;

    Runtime();

    GuestMemory &memory() noexcept { return memory_; }
    const GuestMemory &memory() const noexcept { return memory_; }
    NidRegistry &nids() noexcept { return nids_; }
    const NidRegistry &nids() const noexcept { return nids_; }

    // Address may include bit 0 = 1 for Thumb functions; both encoded and aligned
    // lookups are supported cleanly.
    void register_function(std::uint32_t address, RecompiledFunction fn, std::string name);
    void register_hle(std::string library, std::uint32_t nid, HleFunction fn);
    void register_hle_variable(std::string library, std::uint32_t nid, std::uint32_t value);
    [[nodiscard]] std::optional<std::uint32_t> resolve_hle_variable(std::string_view library, std::uint32_t nid) const;
    std::size_t bind_hle_variables(const VitaElfImage &elf, std::uint32_t load_base = 0x81000000u);
    [[nodiscard]] bool has_function(std::uint32_t address) const noexcept;
    [[nodiscard]] bool can_dispatch(std::uint32_t address) const noexcept;
    [[nodiscard]] std::size_t function_count() const noexcept { return functions_.size(); }

    void set_fallback_interpreter(const ArmInterpreter *interpreter, std::uint64_t max_steps = 0u) noexcept {
        fallback_interpreter_ = interpreter;
        fallback_max_steps_ = max_steps;
    }
    [[nodiscard]] const ArmInterpreter *fallback_interpreter() const noexcept { return fallback_interpreter_; }
    void dispatch_fallback(std::uint32_t target_encoded_pc, ArmContext &ctx);

    // VFS directory roots for game data and baked-in fan-translation overrides.
    void set_app_root(std::filesystem::path root) { app_root_ = std::move(root); }
    void set_patch_root(std::filesystem::path root) { patch_root_ = std::move(root); }
    void set_savedata_root(std::filesystem::path root) { savedata_root_ = std::move(root); }
    [[nodiscard]] const std::filesystem::path &app_root() const noexcept { return app_root_; }
    [[nodiscard]] const std::filesystem::path &patch_root() const noexcept { return patch_root_; }
    [[nodiscard]] const std::filesystem::path &savedata_root() const noexcept { return savedata_root_; }

    void run(std::uint32_t entry_encoded_pc, ArmContext &ctx, std::uint64_t max_dispatches = 10'000'000u);
    void dispatch_call(std::uint32_t target_encoded_pc, ArmContext &ctx);
    void invoke_import(std::string_view library, std::uint32_t nid, ArmContext &ctx);
    void invoke_import_cached(std::uint32_t slot, std::string_view library, std::uint32_t nid, ArmContext &ctx);

    void stop(std::string reason);
    [[nodiscard]] bool stopped() const noexcept { return stopped_; }
    [[nodiscard]] const std::string &stop_reason() const noexcept { return stop_reason_; }
    [[nodiscard]] std::uint32_t last_dispatch_pc() const noexcept { return last_dispatch_pc_; }
    [[nodiscard]] const std::string &last_import() const noexcept { return last_import_; }

    // Set the thread entry point to jump to after module_start returns to sentinel.
    void set_thread_entry(std::uint32_t entry) { thread_entry_ = entry; }
    [[nodiscard]] std::uint32_t thread_entry() const noexcept { return thread_entry_; }

    // Framebuffer support for display output.
    void set_framebuffer(std::uint32_t addr, std::uint32_t size) {
        framebuffer_addr_ = addr;
        framebuffer_size_ = size;
    }
    [[nodiscard]] std::uint32_t framebuffer_addr() const noexcept { return framebuffer_addr_; }
    [[nodiscard]] std::uint32_t framebuffer_size() const noexcept { return framebuffer_size_; }

    // SDL2 window handle for display output (set by main.cpp, used by HLE).
    void set_sdl_window(void *win) { sdl_window_ = win; }
    [[nodiscard]] void *sdl_window() const noexcept { return sdl_window_; }

    // SDL2 hardware renderer for accelerated display.
    void set_sdl_renderer(void *ren) { sdl_renderer_ = ren; }
    [[nodiscard]] void *sdl_renderer() const noexcept { return sdl_renderer_; }

    // SDL2 framebuffer texture for hardware-accelerated blitting.
    void set_framebuffer_texture(void *tex) { framebuffer_texture_ = tex; }
    [[nodiscard]] void *framebuffer_texture() const noexcept { return framebuffer_texture_; }

    void unsupported(std::uint32_t pc, std::uint32_t raw, const std::string &reason);
    void svc(std::uint32_t pc, std::uint32_t imm, ArmContext &ctx);

private:
    static constexpr std::uint32_t kGuestReturnSentinel = 0xFFFFFFFEu;

    struct RegisteredFunction {
        RecompiledFunction fn{};
        std::string name;
    };

    GuestMemory memory_;
    NidRegistry nids_;
    std::unordered_map<std::uint32_t, RegisteredFunction> functions_;
    std::unordered_map<std::string, HleFunction> hle_handlers_;
    std::unordered_map<std::string, std::uint32_t> hle_variables_;
    std::vector<HleFunction *> cached_import_slots_;
    const ArmInterpreter *fallback_interpreter_{nullptr};
    std::uint64_t fallback_max_steps_{0u};

    std::filesystem::path app_root_;
    std::filesystem::path patch_root_;
    std::filesystem::path savedata_root_;

    bool stopped_{false};
    std::string stop_reason_;
    std::uint32_t last_dispatch_pc_{0};
    std::string last_import_;
    std::uint32_t thread_entry_{0};
    std::uint32_t framebuffer_addr_{0};
    std::uint32_t framebuffer_size_{0};

    void *sdl_window_{nullptr};
    void *sdl_renderer_{nullptr};
    void *framebuffer_texture_{nullptr};
};

} // namespace vitarecomp
