#include "save_dialog.hpp"
#include "vitahle/hle_runtime.hpp"

#include <array>
#include <chrono>
#include <utility>

#ifdef VITAHLE_HAS_SDL2
#include <SDL2/SDL.h>
#endif

namespace vitahle {

#ifdef VITAHLE_HAS_SDL2
constexpr std::pair<SDL_Scancode, std::uint32_t> bindings[]{
    {SDL_SCANCODE_BACKSPACE, 0x000001u}, {SDL_SCANCODE_SPACE, 0x000008u},
    {SDL_SCANCODE_UP, 0x000010u}, {SDL_SCANCODE_RIGHT, 0x000020u},
    {SDL_SCANCODE_DOWN, 0x000040u}, {SDL_SCANCODE_LEFT, 0x000080u},
    {SDL_SCANCODE_Q, 0x000100u}, {SDL_SCANCODE_E, 0x000200u},
    {SDL_SCANCODE_X, 0x001000u}, {SDL_SCANCODE_ESCAPE, 0x002000u},
    {SDL_SCANCODE_C, 0x002000u}, {SDL_SCANCODE_V, 0x004000u},
    {SDL_SCANCODE_RETURN, 0x004000u}, {SDL_SCANCODE_Z, 0x008000u},
};
#endif

void KeyboardInput::press(int scancode) {
#ifdef VITAHLE_HAS_SDL2
    if (captured) return;
    for (const auto &[key, mask] : bindings) {
        if (scancode != key) continue;
        if (dialog && dialog->active()) {
            // The guest can close the dialog before the next controller poll.
            blocked |= mask;
            dialog->press(mask);
        } else pending |= mask;
        break;
    }
#else
    (void)scancode;
#endif
}

std::uint32_t KeyboardInput::sample(const std::uint8_t *keys) {
    auto held = pad_held;
#ifdef VITAHLE_HAS_SDL2
    if (keys) for (const auto &[key, mask] : bindings) if (keys[key]) held |= mask;
#else
    (void)keys;
#endif
    const auto taps = consume();
    if (captured || (dialog && dialog->active())) {
        blocked = held;
        return 0;
    }
    // Don't let an Escape or controller button used to dismiss an overlay
    // also confirm a choice in the game while it is still held.
    blocked = suppress_held ? held : (blocked & held);
    suppress_held = false;
    return taps | (held & ~blocked);
}

void register_sce_ctrl_touch(vitarecomp::Runtime &runtime, std::shared_ptr<KeyboardInput> keyboard) {
    runtime.register_hle("SceCtrl", 0xA497B150u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 0u; // sceCtrlSetSamplingMode
    });
    runtime.register_hle("SceCtrl", 0x67E7AB83u, [keyboard](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceCtrlReadBufferPositive writes 32-byte SceCtrlData samples.
        const auto dest = ctx.gpr[1];
        if (!ctx.gpr[2]) { ctx.gpr[0] = 0; return; }
        if (!dest || !rt.memory().is_mapped(dest, 32u)) {
            ctx.gpr[0] = 0xFFFFFFFFu;
            return;
        }
        std::uint32_t buttons = 0;
#ifdef VITAHLE_HAS_SDL2
        const auto *window = static_cast<SDL_Window *>(rt.sdl_window());
        if (window && SDL_GetKeyboardFocus() == window) {
            buttons = keyboard->sample(SDL_GetKeyboardState(nullptr));
        } else if (keyboard->headless) {
            buttons = keyboard->sample(nullptr);
        } else {
            keyboard->clear();
        }
#else
        if (keyboard->headless) buttons = keyboard->sample(nullptr);
#endif
        if (keyboard->dialog && keyboard->dialog->active()) buttons = 0;
        const auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        auto &mem = rt.memory();
        const std::array<std::uint8_t, 32> sample{};
        mem.write_bytes(dest, sample);
        mem.write64(dest, static_cast<std::uint64_t>(timestamp));
        mem.write32(dest + 8u, buttons);
        mem.write32(dest + 12u, 0x80808080u);
        ctx.gpr[0] = 1u;
    });
    runtime.register_hle("SceTouch", 0x1B9C5D14u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 0u; // sceTouchSetSamplingState
    });
    runtime.register_hle("SceTouch", 0x169A1D58u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceTouchPeek(port, pData, nBufs)
        const std::uint32_t data_ptr = ctx.gpr[1];
        if (data_ptr != 0u && rt.memory().is_mapped(data_ptr, 16u)) {
            rt.memory().zero_bytes(data_ptr, 16u);
        }
        ctx.gpr[0] = 0u;
    });
    runtime.register_hle("SceTouch", 0x10A2CA25u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        // sceTouchGetPanelInfo(port, *info)
        const std::uint32_t info_ptr = ctx.gpr[1];
        if (info_ptr != 0u && rt.memory().is_mapped(info_ptr, 16u)) {
            rt.memory().zero_bytes(info_ptr, 16u);
        }
        ctx.gpr[0] = 0u; // SCE_OK
    });
    runtime.register_hle("SceTouch", 0xB18370C2u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 0u; // sceTouchEnableTouchForce
    });
}

} // namespace vitahle
