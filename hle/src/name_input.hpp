#pragma once

#include "overlay.hpp"
#include "vitahle/hle_runtime.hpp"

#include <array>
#include <string>
#include <string_view>

namespace vitahle {

// The host collects replacement names. Only a poll from the guest's main
// name grid can apply them, so transitions and variant lists cannot edit saves.
class NameInput {
    std::array<std::string, 2> fields;
    int field = 1;
    bool eligible = false, editing = false, pending = false, started_text = false;
    Uint64 ready_until = 0;

    void close(KeyboardInput &keys) {
        if (!editing) return;
        if (started_text) SDL_StopTextInput();
        editing = pending = started_text = false;
        fields = {};
        keys.set_capture(false);
    }

    static std::array<std::uint8_t, 11> encode(std::string_view value) {
        // One native Shift-JIS cell per letter, then a trailing NUL.
        std::array<std::uint8_t, 11> bytes{};
        unsigned i = 0;
        for (char c : value) {
            bytes[i++] = 0x82;
            bytes[i++] = static_cast<std::uint8_t>(c >= 'a' ? c - 'a' + 0x81 :
                                                   c >= 'A' ? c - 'A' + 0x60 : c - '0' + 0x4f);
        }
        return bytes;
    }

public:
    bool active() const { return editing; }

    void scene(KeyboardInput &keys, bool enabled) {
        eligible = enabled;
        // The freshness check gates opening the editor. A slow guest frame
        // must not discard a draft while keyboard capture is already active.
        if (!eligible) {
            ready_until = 0;
            close(keys);
        }
    }

    void update(vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx,
                KeyboardInput &keys, bool english) {
        ctx.gpr[0] = 0;
        if (!english || !eligible) return;
        ready_until = SDL_GetTicks64() + 500;
        if (!pending) return;
        // Resolve both fields afresh on the guest update thread. Keep blank
        // replacements intact, including the six-letter ASCII default.
        std::array<unsigned, 2> addresses{};
        for (unsigned i = 0; i < 2; ++i) {
            auto call = ctx;
            call.gpr[0] = i;
            rt.dispatch_call(0x81067277u, call);
            addresses[i] = call.gpr[0];
            if (rt.stopped() || !addresses[i] || !rt.memory().is_mapped(addresses[i], 11)) {
                close(keys);
                return;
            }
        }
        if (addresses[1] == addresses[0] + 11) {
            for (unsigned i = 0; i < 2; ++i) {
                if (fields[i].empty()) continue;
                rt.memory().write_bytes(addresses[i], encode(fields[i]));
                ctx.gpr[0] = 1; // Refresh the guest labels and cursor.
            }
        }
        close(keys);
    }

    bool key(KeyboardInput &keys, int code, bool repeat, Uint64 now) {
        if (!editing) {
            if (!eligible || !ready_until || now > ready_until || code != SDL_SCANCODE_TAB || repeat)
                return false;
            editing = true;
            field = 1;
            keys.set_capture(true);
            started_text = SDL_WasInit(SDL_INIT_VIDEO) && !SDL_IsTextInputActive();
            if (started_text) SDL_StartTextInput();
        } else if (code == SDL_SCANCODE_ESCAPE) {
            close(keys);
        } else if (!pending && (!repeat || code == SDL_SCANCODE_BACKSPACE)) {
            if (code == SDL_SCANCODE_TAB) field ^= 1;
            if (code == SDL_SCANCODE_LEFT) field = 0;
            if (code == SDL_SCANCODE_RIGHT) field = 1;
            if (code == SDL_SCANCODE_BACKSPACE && !fields[field].empty()) fields[field].pop_back();
            if (code == SDL_SCANCODE_RETURN || code == SDL_SCANCODE_KP_ENTER) pending = true;
        }
        return true;
    }

    bool text(std::string_view input) {
        if (!editing || pending) return false;
        auto &name = fields[field];
        for (char c : input) {
            if (name.size() == 5) break;
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
                name += c;
        }
        return true;
    }

    void draw(SDL_Renderer *renderer, const SDL_Rect &dst) const {
        if (!editing) return;
        Overlay ui(renderer, dst);
        constexpr unsigned ink = 0x211420, gold = 0xedc38e, white = 0xfff4e6;
        ui.box(136, 193, 688, 208, gold);
        ui.box(138, 195, 684, 204, ink);
        ui.label(170, 215, "TYPE UP TO 5 LETTERS OR DIGITS PER NAME", 2, gold);
        for (int i = 0; i < 2; ++i) {
            const int x = 170 + 320 * i;
            ui.label(x, 251, i ? "FIRST NAME" : "FAMILY NAME", 2, white);
            ui.box(x, 277, 276, 42, field == i ? 0x932745 : 0x473240);
            if (fields[i].empty()) ui.label(x + 13, 291, "KEEP CURRENT", 2, gold);
            else ui.label(x + 13, 287, fields[i], 3, white, true);
            ui.label(x + 193, 291, std::to_string(fields[i].size()) + " OF 5", 2, gold);
        }
        ui.label(170, 337, "TAB SWITCH FIELD    BACKSPACE ERASE", 2, white);
        ui.label(170, 367, "ENTER APPLY    ESC CANCEL", 2, gold);
    }
};

} // namespace vitahle
